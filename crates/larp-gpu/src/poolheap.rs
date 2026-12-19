//! Overlap guards adapted from RicerBoy/DropItLikeItsHot 3cce948, skuza-oss/vodka
//! 926b76c (#215, #443 ea14568 by rison1337), larpcity/larp #1816 (hasmangreg,
//! ivorycrayon). GPL-3.0-or-later. See CREDITS.md.
//!
//! The title's alias pool on the host: its resources' host copies share
//! memory where the title has them share physical pages.
//!
//! The title's render targets, the other textures its passes write and its
//! pass-lifetime buffers lie in one reservation, the alias pool, whose
//! address pages show few physical pages: resources whose passes do not
//! overlap are given the same pages.
//! A drive as a Series S had 1,739 MiB of addresses over 360 MiB of pages.
//! A host copy of memory of its own for each resource holds what the
//! addresses come to, not what the pages do: 1,072 MiB for the 530
//! resources used in one run, 1,645 for all 644.
//!
//! Here the pool's resources are placed in one heap, and two of them
//! overlap in it only if the title has them share a physical page. That
//! restriction is what makes the title's own records enough: the title
//! takes a resource into use by a barrier from the undefined layout, with
//! the discard flag or a clear behind it for a texture, and at that barrier
//! puts every resource that shares a page with it back to undefined
//! (`crate::barriers` passes them unchanged), which is what D3D12 asks of
//! resources that share memory. Two resources the title does not have
//! share get no such barriers between them, however far apart their passes
//! are, so they never overlap here. The title's pages cannot be followed
//! page by page: it gives a resource pages that are not next to each
//! other, and a placed resource is one range of its heap. So the layer
//! packs them itself under the restriction, which came to 387 MiB for
//! those 530 resources and 476 for the 644.
//!
//! **The members** are the title's objects at addresses in the pool
//! ([`member`], at `crate::resource` `create_at_address`; [`gone`] at their
//! end). The title places the pool and creates every object of it before
//! any is used, at start-up and again at a frame reset, where it frees the
//! reservation and takes a new one.
//!
//! **The layout** of a reservation is made at the first host copy asked
//! for in it ([`texture`], [`buffer`]): each member's size and alignment
//! from the device, the physical pages under it from `larp_hle`
//! (`crate::regions::pool_pages`), the members packed largest first at the
//! lowest offset where everything they would overlap shares a page with
//! them, and a heap of what that comes to. A host whose heaps hold one kind
//! of resource gets a heap for targets, one for other textures and one for
//! buffers. A member made after the layout, or whose description is not
//! the one laid out, gets memory of its own as before (counted).
//!
//! One kind of target overlaps nothing ([`half_packed_target`]): what the
//! water's traced reflections show depends on what lies over their target
//! in the heap, which is not what lies there on the console: red edges on
//! water at night (RTX 3060 Ti, 8 GB). In memory of its own they are gone.
//! Such a member is moved out once everything is packed ([`apart`]), so
//! every other member stays where it was.
//!
//! A placed resource holds its heap (private data), so a layout whose
//! reservation the title freed is dropped here and its heap goes with the
//! last resource in it.
//!
//! Sharing is for a card that has no room for a host copy each
//! (`crate::cardmem::share_pool`); with room, nothing here is used.
//!
//! Lock order: [`STATE`] is taken under a texture's own lock
//! (`crate::resource` `hosted`); a buffer's copy asks for its place with no
//! lock of `crate::shadow`'s held. Under it only the reservations' lock
//! (`crate::regions`) is taken, and `larp_hle`'s table of pages is
//! asked without waiting for it. A place is fixed per member and nothing
//! is reserved by asking: a copy made and let go unused (another thread's
//! was stored first) leaves nothing behind.

use std::collections::{BTreeMap, HashMap};
use std::sync::Mutex;
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};

use windows::Win32::Graphics::Direct3D12::{
    D3D12_FEATURE_D3D12_OPTIONS, D3D12_FEATURE_DATA_D3D12_OPTIONS, D3D12_HEAP_DESC, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
    D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES, D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES, D3D12_HEAP_FLAG_NONE,
    D3D12_HEAP_FLAGS, D3D12_HEAP_PROPERTIES, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_DESC, D3D12_RESOURCE_DIMENSION_BUFFER,
    D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_HEAP_TIER_2, ID3D12Heap,
    ID3D12Resource,
};

const PAGE: usize = 64 << 10;

/// A title object at an address of the pool.
struct Member {
    /// The object (several may be made at one address; the last is the
    /// member).
    object: usize,
    /// The end of its title memory.
    end: usize,
    /// Its host copy's description (a buffer's: its bytes on 64 KiB), and
    /// the formats a texture's host copy is made castable to
    /// (`crate::formatviews::casts_for`).
    desc: D3D12_RESOURCE_DESC,
    casts: Box<[u32]>,
}

/// Where a member's host copy lies.
struct Place {
    heap: usize,
    offset: u64,
    desc: D3D12_RESOURCE_DESC,
}

/// A reservation's layout.
struct Layout {
    range: (usize, usize),
    /// Which placement of the pool it is of
    /// (`crate::regions::pool_placements`).
    placement: u64,
    heaps: Vec<ID3D12Heap>,
    places: HashMap<usize, Place>,
}
// SAFETY: `ID3D12Heap` is COM free-threaded; all other fields are plain values.
unsafe impl Send for Layout {}

#[derive(Default)]
struct State {
    /// By address.
    members: BTreeMap<usize, Member>,
    layouts: Vec<Layout>,
    /// Reservations (with their placement) no heap could be made for: not
    /// tried again.
    refused: Vec<(usize, usize, u64)>,
}
// SAFETY: D3D12 objects are free-threaded.
unsafe impl Send for State {}

impl State {
    /// Prunes stale `refused` entries and extracts layouts from earlier pool
    /// placements or freed reservations so callers can retire their `ID3D12Heap`
    /// references after dropping [`STATE`].
    fn take_stale(&mut self, placement: u64, live: &[(usize, usize)]) -> Vec<Layout> {
        self.refused.retain(|r| r.2 == placement && live.contains(&(r.0, r.1)));
        let mut keep = Vec::with_capacity(self.layouts.len());
        let mut stale = Vec::new();
        for layout in self.layouts.drain(..) {
            if layout.placement == placement && live.contains(&layout.range) {
                keep.push(layout);
            } else {
                stale.push(layout);
            }
        }
        self.layouts = keep;
        stale
    }
}

static STATE: Mutex<Option<State>> = Mutex::new(None);

fn state() -> std::sync::MutexGuard<'static, Option<State>> {
    STATE.lock().unwrap_or_else(|e| e.into_inner())
}

// Since the start.
const LAID_OUT: usize = 0;
const PLACED_TEXTURES: usize = 1;
const PLACED_BUFFERS: usize = 2;
/// A host copy asked for at a pool address that the layout does not have
/// (made after it), and one whose description is not the one laid out.
const LATE: usize = 3;
const UNLIKE: usize = 4;
/// The pages could not be asked without waiting; a heap was refused; a
/// placement was refused (the caller then makes the copy on its own).
const BUSY: usize = 5;
const NO_HEAP: usize = 6;
const REFUSED: usize = 7;
const COUNTS: usize = 8;
static COUNT: [AtomicU64; COUNTS] = [const { AtomicU64::new(0) }; COUNTS];
/// Of the layout made last: members, the bytes of a host copy each, the
/// heaps' bytes.
static LAST: [AtomicU64; 3] = [const { AtomicU64::new(0) }; 3];

/// The title made `object`, of host description `desc`, at `[address,
/// end)` (a buffer's: its bytes on 64 KiB): a member, if the address is in
/// the pool.
/// `casts`: the formats a texture's host copy is made castable to.
pub(crate) fn member(object: usize, address: usize, end: usize, desc: D3D12_RESOURCE_DESC, casts: Box<[u32]>) {
    if crate::regions::pool_range_of(address).is_none() {
        return;
    }
    state().get_or_insert_with(State::default).members.insert(address, Member { object, end, desc, casts });
}

/// `object` at `address` ended.
pub(crate) fn gone(object: usize, address: usize) {
    let mut g = state();
    let Some(s) = g.as_mut() else { return };
    if s.members.get(&address).is_some_and(|m| m.object == object) {
        s.members.remove(&address);
    }
}

/// Where the host copy of the texture at `address`, of host description
/// `desc`, is placed: the heap and the offset. `None`: it is made with
/// memory of its own.
pub(crate) fn texture(address: usize, desc: &D3D12_RESOURCE_DESC) -> Option<(ID3D12Heap, u64)> {
    let found = place(address, desc);
    if found.is_some() {
        COUNT[PLACED_TEXTURES].fetch_add(1, Relaxed);
    }
    found
}

/// As [`texture`], for the host copy of the buffer at `address` of `size`
/// bytes (on 64 KiB).
pub(crate) fn buffer(address: usize, size: u64) -> Option<(ID3D12Heap, u64)> {
    let found = place(address, &buffer_desc(size));
    if found.is_some() {
        COUNT[PLACED_BUFFERS].fetch_add(1, Relaxed);
    }
    found
}

/// A placement the host refused: the caller made the copy on its own.
pub(crate) fn refused() {
    COUNT[REFUSED].fetch_add(1, Relaxed);
}

/// `resource`, placed in `heap`, holds it until the host destroys it.
/// `false` where it cannot be made to (said once): the caller lets the
/// resource go and makes the copy on its own.
pub(crate) fn hold(resource: &ID3D12Resource, heap: &ID3D12Heap) -> bool {
    // {8E0B2F64-6C1D-4E57-9A33-51D0C7A4E2B9}
    const KEY: windows::core::GUID = windows::core::GUID::from_u128(0x8e0b2f64_6c1d_4e57_9a33_51d0c7a4e2b9);
    // SAFETY: a plain call on a live object; the host takes a reference of
    // its own to the heap and releases it when it destroys the resource.
    match unsafe { resource.SetPrivateDataInterface(&KEY, heap) } {
        Ok(()) => true,
        Err(e) => {
            static SAID: std::sync::Once = std::sync::Once::new();
            SAID.call_once(|| tracing::warn!(error = %e, "alias pool: a resource placed in its heap could not be made to hold the heap: made on its own (said once)"));
            false
        }
    }
}

/// The description of a host buffer of `size` bytes, as
/// `Host::uav_buffer_from` makes it.
pub(crate) fn buffer_desc(size: u64) -> D3D12_RESOURCE_DESC {
    use windows::Win32::Graphics::Direct3D12::{D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
    use windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC;
    D3D12_RESOURCE_DESC {
        Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
        Width: size.max(1),
        Height: 1,
        DepthOrArraySize: 1,
        MipLevels: 1,
        SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
        Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        Flags: D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
        ..Default::default()
    }
}

fn same(a: &D3D12_RESOURCE_DESC, b: &D3D12_RESOURCE_DESC) -> bool {
    (a.Dimension, a.Width, a.Height, a.DepthOrArraySize, a.MipLevels, a.Format, a.SampleDesc.Count, a.SampleDesc.Quality, a.Flags)
        == (b.Dimension, b.Width, b.Height, b.DepthOrArraySize, b.MipLevels, b.Format, b.SampleDesc.Count, b.SampleDesc.Quality, b.Flags)
}

fn place(address: usize, desc: &D3D12_RESOURCE_DESC) -> Option<(ID3D12Heap, u64)> {
    let range = crate::regions::pool_range_of(address)?;
    if !crate::cardmem::share_pool() {
        return None;
    }
    let placement = crate::regions::pool_placements();
    let mut g = state();
    let s = g.as_mut()?;
    if !s.layouts.iter().any(|l| l.range == range && l.placement == placement) {
        // The layouts of placements before this one go, and of reservations
        // the title freed: their heaps stay with what is still placed in
        // them.
        let live = crate::regions::pool_ranges();
        s.layouts.retain(|l| l.placement == placement && live.contains(&l.range));
        s.refused.retain(|r| r.2 == placement && live.contains(&(r.0, r.1)));
        if s.refused.contains(&(range.0, range.1, placement)) {
            return None;
        }
        match lay_out(&s.members, range, placement) {
            Ok(layout) => s.layouts.push(layout),
            Err(Why::Busy) => {
                COUNT[BUSY].fetch_add(1, Relaxed);
                return None;
            }
            Err(Why::NoHeap) => {
                COUNT[NO_HEAP].fetch_add(1, Relaxed);
                s.refused.push((range.0, range.1, placement));
                return None;
            }
        }
    }
    let layout = s.layouts.iter().find(|l| l.range == range && l.placement == placement)?;
    let Some(place) = layout.places.get(&address) else {
        COUNT[LATE].fetch_add(1, Relaxed);
        return None;
    };
    if !same(&place.desc, desc) {
        COUNT[UNLIKE].fetch_add(1, Relaxed);
        return None;
    }
    Some((layout.heaps[place.heap].clone(), place.offset))
}

/// Retires layouts (and their `ID3D12Heap` references) from earlier pool
/// placements or freed reservations once in-flight GPU submissions finish,
/// rather than holding 387–476 MiB heaps until the next `place()`.
pub(crate) fn reclaim_stale() {
    let stale = {
        let mut g = state();
        let Some(s) = g.as_mut() else { return };
        if s.layouts.is_empty() && s.refused.is_empty() {
            return;
        }
        let placement = crate::regions::pool_placements();
        let live = crate::regions::pool_ranges();
        s.take_stale(placement, &live)
    };
    for layout in stale {
        let total_bytes = layout.range.1.saturating_sub(layout.range.0);
        let n = layout.heaps.len().max(1);
        let per_heap = total_bytes / n;
        for heap in layout.heaps {
            crate::host::retire_release(per_heap, heap);
        }
    }
}

enum Why {
    Busy,
    NoHeap,
}

/// Which heap a resource of `desc` goes in on a host whose heaps hold one
/// kind: targets, other textures, buffers.
fn kind(desc: &D3D12_RESOURCE_DESC) -> usize {
    if desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER {
        2
    } else if (desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)).0 != 0 {
        0
    } else {
        1
    }
}

/// The residency priority a member would receive if committed on its own.
fn member_priority(desc: &D3D12_RESOURCE_DESC) -> Option<crate::residency::Priority> {
    if desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER {
        Some(crate::residency::Priority::Elevated)
    } else {
        crate::residency::for_texture_flags(desc.Flags.0 as u32)
    }
}

/// Strongest residency priority among the resources placed in one alias-pool
/// heap. D3D12 requires `SetResidencyPriority` on the owning `ID3D12Heap`
/// (never on placed resources), so a heap holding any render target or
/// depth-stencil surface gets `Critical`, one holding shader-writable UAV
/// textures or pass-lifetime buffers gets `Elevated`, and a heap with only
/// read-only textures (or no members) stays at WDDM's default `NORMAL`.
fn heap_priority<'a>(members: impl IntoIterator<Item = &'a D3D12_RESOURCE_DESC>) -> Option<crate::residency::Priority> {
    use crate::residency::Priority;
    let mut best = None;
    for desc in members {
        match member_priority(desc) {
            Some(Priority::Critical) => return Some(Priority::Critical),
            Some(Priority::Elevated) => best = Some(Priority::Elevated),
            Some(Priority::Low) | None => {}
        }
    }
    best
}

struct One {
    address: usize,
    desc: D3D12_RESOURCE_DESC,
    bytes: u64,
    size: u64,
    alignment: u64,
    heap: usize,
}

#[derive(Clone, Copy, Default)]
struct Rules {
    limit: bool,
    split: bool,
}

#[derive(Clone, Copy)]
struct Span {
    index: usize,
    from: usize,
    to: usize,
}

// Intersect within a physical page, counting a byte only once even if
// a member maps that physical page at several virtual addresses.
fn add_page(spans: &mut Vec<Span>, shares: &mut [Vec<bool>], common: &mut [Vec<u64>]) {
    if !common.is_empty() {
        spans.sort_unstable_by_key(|s| (s.index, s.from));
        spans.dedup_by(|next, prev| {
            if next.index != prev.index || next.from > prev.to {
                return false;
            }
            prev.to = prev.to.max(next.to);
            true
        });
    }
    for (n, a) in spans.iter().enumerate() {
        for b in &spans[n + 1..] {
            let (i, j) = (a.index, b.index);
            if i == j {
                continue;
            }
            shares[i][j] = true;
            shares[j][i] = true;
            if !common.is_empty() {
                let bytes = a.to.min(b.to).saturating_sub(a.from.max(b.from)) as u64;
                common[i][j] += bytes;
                common[j][i] += bytes;
            }
        }
    }
}

/// Scale the physical intersection to both host footprints. Round down
/// on each side so padding cannot enlarge the allowed fraction.
fn allowed_overlap(common: u64, a: &One, b: &One) -> u64 {
    let scale = |r: &One| {
        (u128::from(common.min(r.bytes)) * u128::from(r.size) / u128::from(r.bytes.max(1))) as u64
    };
    scale(a).min(scale(b))
}

/// 691c456b95e4519f writes the wide UAV, ee153b918d4ef2c9 samples it.
/// A partial alias with the packed RT need not cover the same texels on
/// the host. Only identical full spans with equal host sizes may alias.
fn shoreline_pair(a: &One, b: &One) -> bool {
    use windows::Win32::Graphics::Direct3D12::{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS as UAV,
    };
    use windows::Win32::Graphics::Dxgi::Common::{
        DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
    };
    let (wide, packed) = if a.desc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT {
        (a, b)
    } else {
        (b, a)
    };
    wide.desc.Format == DXGI_FORMAT_R32G32B32A32_FLOAT
        && packed.desc.Format == DXGI_FORMAT_R11G11B10_FLOAT
        && wide.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
        && packed.desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
        && wide.desc.Flags == UAV
        && packed.desc.Flags == (UAV | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
}

fn shoreline_split(a: &One, b: &One, common: u64) -> bool {
    shoreline_pair(a, b) && (common != a.bytes || common != b.bytes || a.size != b.size)
}

/// Whether `one` is a packed float target (R11G11B10F, written as a target
/// and unordered) of half the size of another one among `ones`: what the
/// title traces its reflections and light into at half the render size, and
/// the steps of its bloom. The water's is the one whose memory is seen: the
/// title takes it into use with the discard flag, the resolves of the rays
/// and 09a73f5bcb3ee2e8 write it, 9a33a94e28209a2f reads it. Moving it alone
/// took the red away, moving other targets did not. The title says nothing
/// here that tells it from the others, which come to 6 to 18 MiB together.
fn half_packed_target(one: &One, ones: &[One]) -> bool {
    use windows::Win32::Graphics::Direct3D12::{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS as UAV,
    };
    use windows::Win32::Graphics::Dxgi::Common::DXGI_FORMAT_R11G11B10_FLOAT;
    let target = |d: &D3D12_RESOURCE_DESC| {
        d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D
            && d.Format == DXGI_FORMAT_R11G11B10_FLOAT
            && d.Flags == (UAV | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
            && d.MipLevels == 1
            && d.DepthOrArraySize == 1
    };
    let d = &one.desc;
    target(d)
        && ones.iter().any(|o| {
            target(&o.desc) && o.desc.Width == 2 * d.Width && u64::from(o.desc.Height) == 2 * u64::from(d.Height)
        })
}

type Interval = (u64, u64, usize);

fn heap_size(there: &[Interval], ones: &[One]) -> (u64, u64) {
    let top = there
        .iter()
        .map(|p| p.1)
        .max()
        .unwrap_or(0)
        .max(PAGE as u64)
        .next_multiple_of(PAGE as u64);
    let alignment = there
        .iter()
        .map(|p| ones[p.2].alignment)
        .max()
        .unwrap_or(PAGE as u64);
    (top.next_multiple_of(alignment), alignment)
}

struct Packing {
    offsets: Vec<u64>,
    placed: Vec<Vec<Interval>>,
    split: usize,
    rejected: usize,
}

impl Packing {
    fn total(&self, ones: &[One]) -> u64 {
        self.placed.iter().map(|v| heap_size(v, ones).0).sum()
    }
}

fn pack(
    ones: &[One],
    shares: &[Vec<bool>],
    common: &[Vec<u64>],
    heaps_n: usize,
    rules: Rules,
) -> Packing {
    let mut split = 0;
    let mut rejected = 0;
    let mut blocked = vec![false; ones.len()];
    // Largest first, each at the lowest offset (0, or the end of one
    // placed) where everything placed that it would overlap shares a page
    // with it.
    let mut order: Vec<usize> = (0..ones.len()).collect();
    order.sort_by_key(|&i| (std::cmp::Reverse(ones[i].size), ones[i].address));
    let mut placed: Vec<Vec<(u64, u64, usize)>> = vec![Vec::new(); heaps_n];
    let mut ends: Vec<Vec<u64>> = vec![vec![0]; heaps_n];
    let mut offsets = vec![0u64; ones.len()];
    for &i in &order {
        let one = &ones[i];
        let there = &mut placed[one.heap];
        if rules.split {
            for &(_, _, j) in there.iter() {
                blocked[j] = shares[i][j] && shoreline_split(one, &ones[j], common[i][j]);
                split += usize::from(blocked[j]);
            }
        }
        let mut fits = |at: u64, from: u64, to: u64, j: usize| {
            if to <= at || from >= at + one.size {
                return true;
            }
            if !shares[i][j] || blocked[j] {
                return false;
            }
            if rules.split && at != from && shoreline_pair(one, &ones[j]) {
                return false;
            }
            if !rules.limit {
                return true;
            }
            let amount = to.min(at + one.size) - from.max(at);
            let fits = amount <= allowed_overlap(common[i][j], one, &ones[j]);
            rejected += usize::from(!fits);
            fits
        };
        let at = ends[one.heap]
            .iter()
            .map(|&end| end.next_multiple_of(one.alignment))
            .find(|&at| there.iter().all(|&(from, to, j)| fits(at, from, to, j)))
            .expect("the aligned end of the last interval always fits");
        offsets[i] = at;
        there.push((at, at + one.size, i));
        let end = at + one.size;
        let ends = &mut ends[one.heap];
        if let Err(spot) = ends.binary_search(&end) {
            ends.insert(spot, end);
        }
    }
    Packing {
        offsets,
        placed,
        split,
        rejected,
    }
}

/// Moves each of `alone` that overlaps another member in `packing` to the
/// lowest offset of its heap where it overlaps none (a gap, or behind the
/// last), and leaves every other member where it was packed: how many moved.
fn apart(ones: &[One], alone: &[usize], packing: &mut Packing) -> usize {
    let mut moved = 0;
    for &i in alone {
        let one = &ones[i];
        let there = &mut packing.placed[one.heap];
        let free = |there: &[Interval], at: u64| {
            there.iter().all(|&(from, to, j)| j == i || to <= at || from >= at + one.size)
        };
        if free(there, packing.offsets[i]) {
            continue;
        }
        let at = std::iter::once(0)
            .chain(there.iter().filter(|p| p.2 != i).map(|p| p.1.next_multiple_of(one.alignment)))
            .filter(|&at| free(there, at))
            .min()
            .expect("the aligned end of the last interval is free");
        for p in there.iter_mut().filter(|p| p.2 == i) {
            *p = (at, at + one.size, i);
        }
        packing.offsets[i] = at;
        moved += 1;
    }
    moved
}

/// The layout of reservation `range`, the pool's `placement`th, for
/// `members` (module comment).
fn lay_out(members: &BTreeMap<usize, Member>, range: (usize, usize), placement: u64) -> Result<Layout, Why> {
    let host = crate::host::host().ok_or(Why::NoHeap)?;
    let pages = crate::regions::pool_pages(range.0, range.1).ok_or(Why::Busy)?;
    // (The pages come in address order.)
    let under = |from: usize, to: usize| {
        let first = pages.partition_point(|p| p.0 < from & !(PAGE - 1));
        pages[first..].iter().take_while(move |p| p.0 < to).map(move |&(base, page)| {
            (page, from.saturating_sub(base), (to - base).min(PAGE))
        })
    };
    let mut options = D3D12_FEATURE_DATA_D3D12_OPTIONS::default();
    // SAFETY: a plain query into a structure of the size given.
    let one_heap = unsafe {
        host.device.CheckFeatureSupport(
            D3D12_FEATURE_D3D12_OPTIONS,
            (&raw mut options).cast(),
            size_of::<D3D12_FEATURE_DATA_D3D12_OPTIONS>() as u32,
        )
    }
    .is_ok()
        && options.ResourceHeapTier.0 >= D3D12_RESOURCE_HEAP_TIER_2.0;
    let mut ones: Vec<One> = Vec::new();
    let mut by_page: HashMap<[usize; 2], Vec<Span>> = HashMap::new();
    for (&address, m) in members.range(range.0..range.1) {
        // One the title gave no pages has no memory of the pool's.
        let mut any = false;
        for (page, from, to) in under(address, m.end) {
            by_page.entry(page).or_default().push(Span { index: ones.len(), from, to });
            any = true;
        }
        if !any {
            continue;
        }
        let (size, alignment) = if m.desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER {
            (m.desc.Width.next_multiple_of(PAGE as u64), PAGE as u64)
        } else {
            // SAFETY: a plain query on a live device.
            let info = unsafe { host.device.GetResourceAllocationInfo(0, &[m.desc]) };
            if info.SizeInBytes == u64::MAX || info.Alignment == 0 {
                by_page.values_mut().for_each(|v| v.retain(|span| span.index != ones.len()));
                continue;
            }
            // What it takes made castable, where the host says: no less
            // than that.
            let castable = castable_info(host, &m.desc, &m.casts);
            (
                info.SizeInBytes.max(castable.map_or(0, |c| c.0)),
                info.Alignment.max(castable.map_or(0, |c| c.1)).max(PAGE as u64),
            )
        };
        ones.push(One {
            address,
            bytes: (m.end - address) as u64,
            desc: m.desc,
            size,
            alignment,
            heap: if one_heap { 0 } else { kind(&m.desc) },
        });
    }
    let heaps_n = if one_heap { 1 } else { 3 };
    // Keep both opt-in until the small-card budget has been measured.
    static RULES: std::sync::LazyLock<Rules> = std::sync::LazyLock::new(|| Rules {
        limit: larp_core::switch::on("LARP_ALIAS_OVERLAP_LIMIT"),
        split: larp_core::switch::on("LARP_SHORELINE_ALIAS_SPLIT"),
    });
    let rules = *RULES;
    let mut shares = vec![vec![false; ones.len()]; ones.len()];
    let mut common = if rules.limit || rules.split { vec![vec![0; ones.len()]; ones.len()] } else { Vec::new() };
    for spans in by_page.values_mut() {
        add_page(spans, &mut shares, &mut common);
    }
    let baseline = if common.is_empty() {
        None
    } else {
        Some(pack(&ones, &shares, &[], heaps_n, Rules::default()).total(&ones))
    };
    let mut packing = pack(&ones, &shares, &common, heaps_n, rules);
    let alone: Vec<usize> = (0..ones.len()).filter(|&i| half_packed_target(&ones[i], &ones)).collect();
    let shared = packing.total(&ones);
    let moved = apart(&ones, &alone, &mut packing);
    tracing::info!(
        alone = alone.len(),
        moved,
        more_bytes = packing.total(&ones) - shared,
        "alias pool: the half-size packed float targets overlap nothing"
    );
    let Packing { placed, offsets, split, rejected } = packing;
    let flags: [D3D12_HEAP_FLAGS; 3] = if one_heap {
        [D3D12_HEAP_FLAG_NONE; 3]
    } else {
        [D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS]
    };
    let mut heaps: Vec<ID3D12Heap> = Vec::new();
    let mut held = 0u64;
    for (n, there) in placed.iter().enumerate() {
        let (size, alignment) = heap_size(there, &ones);
        let desc = D3D12_HEAP_DESC {
            SizeInBytes: size,
            Properties: D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_DEFAULT, ..Default::default() },
            Alignment: alignment,
            Flags: flags[n],
        };
        let mut heap: Option<ID3D12Heap> = None;
        // SAFETY: plain creation.
        let made = unsafe { host.device.CreateHeap(&desc, &mut heap) };
        let Some(heap) = made.as_ref().ok().and(heap) else {
            tracing::warn!(
                error = ?made.err(),
                bytes = desc.SizeInBytes,
                "alias pool: no heap for its host copies: each gets memory of its own"
            );
            return Err(Why::NoHeap);
        };
        crate::hostmem::heap(crate::hostmem::Pool::AliasPool, &heap);
        if let Some(priority) = heap_priority(there.iter().map(|p| &ones[p.2].desc)) {
            crate::residency::set_heap(&host.device, &heap, priority);
        }
        crate::host::name(&heap, || format!("the alias pool {:#x}+{:#x}, heap {n}", range.0, range.1 - range.0));
        held += desc.SizeInBytes;
        heaps.push(heap);
    }
    let original = baseline.unwrap_or(held);
    let delta = held as i64 - original as i64;
    tracing::info!(
        members = ones.len(),
        overlap_limit = rules.limit,
        shoreline_split = rules.split,
        split_pairs = split,
        rejected_overlaps = rejected,
        baseline_bytes = original,
        pool_bytes = held,
        delta_bytes = delta,
        delta_mib = delta as f64 / 1048576.0,
        "alias pool: overlap guards"
    );
    let own: u64 = ones.iter().map(|o| o.size).sum();
    COUNT[LAID_OUT].fetch_add(1, Relaxed);
    LAST[0].store(ones.len() as u64, Relaxed);
    LAST[1].store(own, Relaxed);
    LAST[2].store(held, Relaxed);
    tracing::debug!(
        "alias pool: {:#x}+{:#x} laid out on the host: {} members of {} with pages under them, {} MB with memory of its \
         own each, {} MB in {} heap(s), members overlapping only where the title has them share a page",
        range.0,
        range.1 - range.0,
        ones.len(),
        members.range(range.0..range.1).count(),
        own >> 20,
        held >> 20,
        heaps.len(),
    );
    let places = ones
        .iter()
        .enumerate()
        .map(|(i, o)| (o.address, Place { heap: o.heap, offset: offsets[i], desc: o.desc }))
        .collect();
    Ok(Layout { range, placement, heaps, places })
}

/// The size and alignment of a texture of `desc` made castable to `casts`,
/// where there are any and the host has the call that says.
fn castable_info(host: &crate::host::Host, desc: &D3D12_RESOURCE_DESC, casts: &[u32]) -> Option<(u64, u64)> {
    use windows::Win32::Graphics::Direct3D12::{D3D12_MIP_REGION, D3D12_RESOURCE_DESC1, ID3D12Device12};
    use windows::Win32::Graphics::Dxgi::Common::DXGI_FORMAT;
    use windows::core::Interface;
    if casts.is_empty() {
        return None;
    }
    let device: ID3D12Device12 = host.device.cast().ok()?;
    let desc1 = D3D12_RESOURCE_DESC1 {
        Dimension: desc.Dimension,
        Alignment: desc.Alignment,
        Width: desc.Width,
        Height: desc.Height,
        DepthOrArraySize: desc.DepthOrArraySize,
        MipLevels: desc.MipLevels,
        Format: desc.Format,
        SampleDesc: desc.SampleDesc,
        Layout: desc.Layout,
        Flags: desc.Flags,
        SamplerFeedbackMipRegion: D3D12_MIP_REGION::default(),
    };
    let formats: Vec<DXGI_FORMAT> = casts.iter().map(|&f| DXGI_FORMAT(f as i32)).collect();
    let (count, list) = (formats.len() as u32, formats.as_ptr());
    // SAFETY: one description, its one list of `count` formats.
    let info = unsafe { device.GetResourceAllocationInfo3(0, 1, &desc1, Some(&count), Some(&list), None) };
    (info.SizeInBytes != u64::MAX && info.Alignment != 0).then_some((info.SizeInBytes, info.Alignment))
}

/// The diagnostics report's line.
#[cfg(feature = "diagnostics")]
pub(crate) fn report() {
    let c: [u64; COUNTS] = std::array::from_fn(|i| COUNT[i].load(Relaxed));
    let members = state().as_ref().map_or(0, |s| s.members.len());
    tracing::debug!(
        "memory of the alias pool, shared on the host (on: {}): {members} title objects in it now; layouts made {}, the last \
         of {} members, {} MB with memory of its own each, {} MB in its heaps; host copies placed in a heap since the start: \
         {} textures, {} buffers; made with memory of their own: {} not in the layout (made after it), {} of another \
         description than laid out, {} whose placement the host refused (each expected 0); layouts put off because the \
         pages' table was busy {}, heaps refused {}",
        u8::from(crate::cardmem::share_pool()),
        c[LAID_OUT],
        LAST[0].load(Relaxed),
        LAST[1].load(Relaxed) >> 20,
        LAST[2].load(Relaxed) >> 20,
        c[PLACED_TEXTURES],
        c[PLACED_BUFFERS],
        c[LATE],
        c[UNLIKE],
        c[REFUSED],
        c[BUSY],
        c[NO_HEAP],
    );
}

#[cfg(test)]
mod tests {
    use windows::Win32::Graphics::Direct3D12::{
        D3D12_RESOURCE_DIMENSION_TEXTURE2D, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
        D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_NONE,
        D3D12_RESOURCE_FLAGS,
    };

    use super::*;
    use crate::residency::Priority;

    fn tex_desc(flags: D3D12_RESOURCE_FLAGS) -> D3D12_RESOURCE_DESC {
        D3D12_RESOURCE_DESC {
            Dimension: D3D12_RESOURCE_DIMENSION_TEXTURE2D,
            Width: 256,
            Height: 256,
            DepthOrArraySize: 1,
            MipLevels: 1,
            Flags: flags,
            ..Default::default()
        }
    }

    fn placed_member(address: usize, bytes: u64, size: u64) -> One {
        One {
            address,
            bytes,
            size,
            desc: tex_desc(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS),
            alignment: PAGE as u64,
            heap: 0,
        }
    }

    #[test]
    fn allowed_overlap_rounds_down_on_both_sides_without_overflow() {
        let a = placed_member(0, 7, 10);
        let b = placed_member(1, 6, 16);
        assert_eq!(allowed_overlap(3, &a, &b), 4);
        assert_eq!(allowed_overlap(3, &b, &a), 4);
        assert_eq!(allowed_overlap(6, &a, &b), 8);
        assert_eq!(allowed_overlap(0, &a, &b), 0);
        let big = placed_member(2, u64::MAX, u64::MAX);
        assert_eq!(allowed_overlap(u64::MAX, &big, &big), u64::MAX);
        assert_eq!(allowed_overlap(8, &placed_member(3, 0, 9), &b), 0);
    }

    #[test]
    fn physical_intersections_deduplicate_repeated_subranges() {
        let mut shares = vec![vec![false; 3]; 3];
        let mut common = vec![vec![0; 3]; 3];
        let mut spans = vec![
            (0, 20, 50),
            (0, 0, 30),
            (1, 10, 40),
            (1, 10, 40),
            (2, 50, 100),
            (0, 80, 90),
        ]
        .into_iter()
        .map(|(index, from, to)| Span { index, from, to })
        .collect();
        add_page(&mut spans, &mut shares, &mut common);
        assert!(shares[1][2]);
        assert_eq!(
            common,
            vec![vec![0, 30, 10], vec![30, 0, 0], vec![10, 0, 0]]
        );
    }

    #[test]
    fn shoreline_split_separates_only_partial_float_pairs() {
        use windows::Win32::Graphics::Dxgi::Common::{
            DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT,
        };
        let p = PAGE as u64;
        let mut a = placed_member(0, p, p);
        let mut b = placed_member(PAGE, p, p);
        a.desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        b.desc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
        assert!(!shoreline_split(&a, &b, p / 2));
        b.desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        assert!(shoreline_split(&a, &b, p / 2));
        assert!(shoreline_split(&b, &a, p / 2));
        assert!(!shoreline_split(&a, &b, p));
        b.size = 2 * p;
        assert!(shoreline_split(&b, &a, p));
        b.bytes = 2 * p;
        let ones = [a, b];
        let shares = vec![vec![false, true], vec![true, false]];
        let mut common = vec![vec![0, p], vec![p, 0]];
        let original = pack(&ones, &shares, &[], 1, Rules::default());
        assert_eq!(original.offsets, [0, 0]);
        assert_eq!(original.total(&ones), 2 * p);
        let safe = pack(
            &ones,
            &shares,
            &common,
            1,
            Rules {
                split: true,
                limit: false,
            },
        );
        assert_eq!(safe.split, 1);
        assert_eq!(safe.offsets, [2 * p, 0]);
        assert_eq!(safe.total(&ones), 3 * p);
        let cap = Rules {
            split: false,
            limit: true,
        };
        assert_eq!(pack(&ones, &shares, &common, 1, cap).offsets, [0, 0]);
        common[0][1] = p - 1;
        common[1][0] = p - 1;
        let reduced = pack(&ones, &shares, &common, 1, cap);
        assert_eq!(reduced.rejected, 1);
        assert_eq!(reduced.offsets, [2 * p, 0]);
    }

    /// The half-size packed float targets come out of what they were packed over; nothing else
    /// moves, and one that overlaps nothing stays.
    #[test]
    fn half_packed_targets_overlap_nothing_and_the_rest_stays() {
        use windows::Win32::Graphics::Dxgi::Common::{DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT};
        let p = PAGE as u64;
        let both = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        let target = |n: usize, width: u64, height: u32, size: u64| {
            let mut one = placed_member(n * PAGE, size, size);
            one.desc.Width = width;
            one.desc.Height = height;
            one.desc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
            one.desc.Flags = both;
            one
        };
        let full = target(0, 1712, 960, 4 * p);
        let half = target(1, 856, 480, p);
        let other = target(2, 854, 480, p);
        let mut wide = target(3, 856, 480, p);
        wide.desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        let mut read = target(4, 856, 480, p);
        read.desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        let second = target(5, 856, 480, p);
        let ones = [full, half, other, wide, read, second];
        let is: Vec<bool> = ones.iter().map(|o| half_packed_target(o, &ones)).collect();
        assert_eq!(is, [false, true, false, false, false, true]);
        assert!(!half_packed_target(&ones[1], &ones[1..]), "half of nothing");

        // All share one page: all are packed at 0, over the full one.
        let shares = vec![vec![true; ones.len()]; ones.len()];
        let mut packing = pack(&ones, &shares, &[], 1, Rules::default());
        assert_eq!(packing.offsets, [0; 6]);
        assert_eq!(apart(&ones, &[1, 5], &mut packing), 2);
        assert_eq!(packing.offsets, [0, 4 * p, 0, 0, 0, 5 * p]);
        assert_eq!(packing.total(&ones), 6 * p);
        assert_eq!(apart(&ones, &[1, 5], &mut packing), 0, "they overlap nothing now");

        // A gap is taken before the heap grows, at the member's own alignment.
        let mut packing = Packing {
            offsets: vec![0, 2 * p, 6 * p, 2 * p, 2 * p, 8 * p],
            placed: vec![vec![(0, 4 * p, 0), (2 * p, 3 * p, 1), (6 * p, 7 * p, 2), (2 * p, 3 * p, 3), (2 * p, 3 * p, 4), (8 * p, 9 * p, 5)]],
            split: 0,
            rejected: 0,
        };
        assert_eq!(apart(&ones, &[1, 5], &mut packing), 1);
        assert_eq!(packing.offsets, [0, 4 * p, 6 * p, 2 * p, 2 * p, 8 * p]);
        assert_eq!(packing.total(&ones), 9 * p);
    }

    #[test]
    fn alias_pool_heap_priority_matches_strongest_placed_member() {
        let ro_tex = tex_desc(D3D12_RESOURCE_FLAG_NONE);
        let uav_tex = tex_desc(D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        let rt_tex = tex_desc(D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
        let ds_tex = tex_desc(D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
        let buf = buffer_desc(64 << 10);

        // Empty or read-only-only heap stays at WDDM default NORMAL.
        assert_eq!(heap_priority(std::iter::empty()), None);
        assert_eq!(heap_priority([&ro_tex]), None);

        // Tier-1 non-RT/DS texture heap with UAV, or Tier-1 buffer heap -> Elevated.
        assert_eq!(heap_priority([&ro_tex, &uav_tex]), Some(Priority::Elevated));
        assert_eq!(heap_priority([&buf]), Some(Priority::Elevated));
        assert_eq!(heap_priority([&ro_tex, &buf, &uav_tex]), Some(Priority::Elevated));

        // Any RT or DS member (Tier-1 RT/DS heap or Tier-2 shared single heap) -> Critical.
        assert_eq!(heap_priority([&rt_tex]), Some(Priority::Critical));
        assert_eq!(heap_priority([&ds_tex]), Some(Priority::Critical));
        assert_eq!(heap_priority([&ro_tex, &buf, &uav_tex, &rt_tex]), Some(Priority::Critical));
        assert_eq!(heap_priority([&buf, &ds_tex, &ro_tex]), Some(Priority::Critical));
    }

    #[test]
    fn reclaim_stale_extracts_old_placements_and_freed_ranges_while_keeping_live_layouts() {
        fn assert_send<T: Send + 'static>() {}
        assert_send::<Vec<Layout>>();

        let mk = |range: (usize, usize), placement: u64| Layout {
            range,
            placement,
            heaps: Vec::new(),
            places: HashMap::new(),
        };
        let mut s = State {
            members: BTreeMap::new(),
            layouts: vec![
                mk((0x1000, 0x2000), 1), // stale placement
                mk((0x2000, 0x3000), 2), // live range + current placement (keep)
                mk((0x3000, 0x4000), 2), // freed range + current placement (stale)
                mk((0x4000, 0x5000), 2), // live range + current placement (keep)
            ],
            refused: vec![
                (0x1000, 0x2000, 1), // stale placement
                (0x2000, 0x3000, 2), // live + current (keep)
                (0x3000, 0x4000, 2), // freed range
            ],
        };
        let live = [(0x2000, 0x3000), (0x4000, 0x5000)];
        let stale = s.take_stale(2, &live);

        let kept_keys: Vec<_> = s.layouts.iter().map(|l| (l.range, l.placement)).collect();
        let stale_keys: Vec<_> = stale.iter().map(|l| (l.range, l.placement)).collect();
        assert_eq!(kept_keys, [((0x2000, 0x3000), 2), ((0x4000, 0x5000), 2)]);
        assert_eq!(stale_keys, [((0x1000, 0x2000), 1), ((0x3000, 0x4000), 2)]);
        assert_eq!(s.refused, [(0x2000, 0x3000, 2)]);

        // A second pass with unchanged placement/ranges extracts nothing.
        assert!(s.take_stale(2, &live).is_empty());
    }
}
