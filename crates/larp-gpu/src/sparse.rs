// Submit and streaming changes adapted from fixafail/Razor f7792a1 through 5877a47 (GPL-3.0-or-later).
//! Buffers whose card memory follows their use: ray tracing's structure memory and positions'
//! pool (`crate::rt`) and the buffers of streamed geometry's pieces (`crate::pieces`), named by
//! addresses that must not change but used in a part of their size.
//!
//! A [`Sparse`] is a D3D12 reserved buffer (`CreateReservedResource`): its address range is its
//! whole size, and card memory is mapped into it chunk by chunk, a chunk a whole number of
//! 64 KiB tiles (`ID3D12CommandQueue::UpdateTileMappings`, whose ranges count "in tiles (not
//! bytes)"; a reserved resource may "have tiles from multiple heaps"). The memory of a chunk is
//! a piece of a heap of `crate::heaps` (kind `Card`, [`crate::heaps::Tiles`]), counted in the
//! memory account (`crate::hostmem`, the pool of the buffer's [`Class`]) while the chunk holds
//! it and back in the heaps when it does not. A buffer's layout is row-major, reserved or not, so its bytes
//! are where a whole buffer's are.
//!
//! Reserved resources need tiled resources tier 1 (`D3D12_FEATURE_D3D12_OPTIONS`); below it
//! they "cannot be used, not even for buffers". There, or where the creation fails,
//! [`Sparse::new`] makes nothing and the caller makes the buffer whole.
//!
//! "Mappings start off all NULL when a resource is initially created", and on tier 1 "GPU
//! reads or writes to NULL mappings are undefined": nothing may touch a chunk that is not
//! mapped. So what uses bytes of a buffer holds a [`Span`] of them ([`Sparse::span`]): each
//! chunk it touches counts one more user, and a chunk with no memory takes its piece then, at
//! the call, so that a want of heap memory is known where the work can still be refused. The
//! span's drop counts the users down. A chunk is unmapped (no memory), taken (its piece, the
//! mapping not yet on a queue) or mapped. A taken chunk whose users go to none gives its piece
//! back at once: nothing on a queue maps it. A mapped chunk with no user for [`IDLE_US`] is
//! unmapped: a structure freed and another built in its place a frame later costs no queue
//! operation.
//!
//! Acceleration structures (the ray-tracing specification, "Acceleration structure memory
//! restrictions"): "if a tile is ever mapped into an ASB and a non-ASB simultaneously ... this
//! is an error", so a piece is in one buffer at a time: it goes back to the heaps only after
//! its mapping to NULL has run ([`send`]), and a buffer that ends maps its chunks to NULL
//! before its pieces go. "Mapping a tile into or out of an acceleration structure invalidates
//! that tile's contents": a chunk is mapped before the first build into it, and unmapped only
//! with no user, so with no structure that lies in it.
//!
//! The queue operations ([`send`], from `Host::submit` beside the layer's other sends, ahead of
//! the submission's lists and under the submission lock): every taken chunk is mapped, on the
//! graphics queue, the send marked so that every compute submission from here on goes behind
//! it; every chunk to be unmapped is mapped to NULL there, behind every compute flight in the
//! air, and its piece goes back once the submission has finished (`crate::host::retire`). All
//! of a buffer's mappings go to the one queue, so they run in the order they were decided. A
//! span taken while a list is recorded has its chunks mapped at the start of the next
//! submission, whichever it is, ahead of that submission's lists; the list is submitted then or
//! later, behind the mapping in the graphics queue's order or by the compute queue's wait for
//! the sends.
//!
//! The pieces' buffers ([`Class::Geometry`]) are written from the copy queue (a piece's bytes
//! going up, `Host::pieces_send`), which nothing above orders against the graphics queue. So
//! every send that maps a chunk of theirs is followed by a signal of a fence of its own on the
//! graphics queue (`Host::geometry_tiles_sent`), and the copy queue waits for it before the
//! copies of that submission or any later one (`Host::copies_behind_tiles`): a copy into a
//! piece runs with the piece's chunks mapped. An unmapping needs no such wait: a chunk is
//! unmapped only when no piece holds it, and one a piece takes after that is mapped anew, behind
//! the unmapping on the same queue. A copy queued for a piece released since
//! may run with its chunk unmapped, and is dropped there: such a buffer is reserved only from
//! tier 2, where "writes to NULL mappings are discarded" and reads of them give zeros (a read
//! rounded up past a piece's end may reach a chunk with no memory).
//!
//! Lock order: [`SPARSE`] is taken under any of `crate::rt`'s locks (a span dropped with a
//! structure's record, a range of the positions' pool, what a top level holds or what a heap
//! slot shows, under the lock of what held it) and under `crate::pieces`' state (a piece's
//! span taken and dropped), never before one; under it only the heaps'
//! lock is taken (a chunk's piece taken or given back), and under that the list of what was
//! made (`crate::made`, a new heap). The submission lock is held around
//! [`send`] and never taken under [`SPARSE`]; nothing is retired under it.

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

use windows::Win32::Graphics::Direct3D12::*;
use windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC;
use windows::core::Interface;

/// D3D12's tile.
const TILE: u64 = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES as u64;

/// How long a mapped chunk stands with no user before it is unmapped, in microseconds.
const IDLE_US: u64 = 2_000_000;

/// What a buffer is for, for the counts.
#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(usize)]
pub(crate) enum Class {
    /// The positions' pool.
    Positions = 0,
    /// The title's structure memory.
    Structures = 1,
    /// The buffers of streamed geometry's pieces.
    Geometry = 2,
}

/// How many [`Class`]es there are.
const CLASSES: usize = 3;

impl Class {
    /// The pool of the memory account its chunks' memory is counted in.
    fn pool(self) -> crate::hostmem::Pool {
        match self {
            Class::Positions | Class::Structures => crate::hostmem::Pool::RayTracing,
            Class::Geometry => crate::hostmem::Pool::Geometry,
        }
    }

    /// The least tiled resources tier a buffer of it is reserved at: where nothing touches a
    /// chunk that is not mapped, the first; where a read or a late write may (module comment,
    /// the pieces' buffers), the second.
    fn tier(self) -> i32 {
        match self {
            Class::Positions | Class::Structures => D3D12_TILED_RESOURCES_TIER_1.0,
            Class::Geometry => D3D12_TILED_RESOURCES_TIER_2.0,
        }
    }
}

/// A reserved buffer, mapped where it is used. Its memory is let go when the last holder drops
/// it: the owner and every [`Span`] of it.
pub(crate) struct Sparse {
    id: u64,
    resource: ID3D12Resource,
    width: u64,
    /// A chunk's bytes: whole tiles.
    chunk: u64,
    class: Class,
    /// Latched once a shader UAV write is declared on this reserved buffer
    /// (`pieces::gpu_written`), avoiding repeated `SPARSE` lock acquisitions.
    gpu_written: AtomicBool,
}

// SAFETY: D3D12 objects are free-threaded.
unsafe impl Send for Sparse {}
// SAFETY: as above.
unsafe impl Sync for Sparse {}

/// Chunks `first` to `last` of a [`Sparse`] in use: mapped from the next submission on, and not
/// unmapped while the span is held.
pub(crate) struct Span {
    sparse: Arc<Sparse>,
    first: u32,
    last: u32,
}

/// A chunk with memory: its users, its piece, whether its mapping was sent, and since when it
/// has had no user (the time its last user went, in [`crate::host::now_us`]'s microseconds).
struct Chunk {
    users: u32,
    tiles: crate::heaps::Tiles,
    mapped: bool,
    idle_at: Option<u64>,
}

/// A buffer alive, by its id: its chunks with memory, by index. `dead`: its owner and spans are
/// gone; its mapped chunks are mapped to NULL at the next [`send`], then it goes.
struct Entry {
    resource: ID3D12Resource,
    chunk: u64,
    width: u64,
    class: Class,
    /// True once a shader UAV write has been declared on this reserved buffer.
    /// Keeps future `Class::Geometry` tile mappings on `GRAPHICS` (ordered
    /// behind GPU UAV writes) instead of `copy_queue`.
    gpu_written: bool,
    chunks: BTreeMap<u32, Chunk>,
    dead: bool,
}

/// The buffers alive and the work for the next [`send`]: chunks taken (to be mapped), chunks
/// whose last user went (by that time, oldest first; one used again since is passed over), and
/// buffers ended with chunks mapped.
struct Registry {
    buffers: BTreeMap<u64, Entry>,
    next: u64,
    to_map: BTreeSet<(u64, u32)>,
    idle: VecDeque<(u64, u64, u32)>,
    dead: Vec<u64>,
}

// SAFETY: D3D12 objects are free-threaded.
unsafe impl Send for Registry {}

static SPARSE: Mutex<Registry> =
    Mutex::new(Registry { buffers: BTreeMap::new(), next: 0, to_map: BTreeSet::new(), idle: VecDeque::new(), dead: Vec::new() });

fn registry() -> std::sync::MutexGuard<'static, Registry> {
    SPARSE.lock().unwrap_or_else(|e| e.into_inner())
}

/// Lock-free readiness mirrors updated under [`SPARSE`]:
/// - `HAS_IMMEDIATE`: `!to_map.is_empty() || !dead.is_empty()`
/// - `HAS_GEOMETRY_MAPS`: `to_map` contains at least one `Class::Geometry` chunk
/// - `HAS_GPU_WRITTEN_GEOMETRY_MAPS`: `to_map` contains at least one `Class::Geometry`
///   chunk on a `gpu_written` reserved buffer (which always maps on `GRAPHICS`)
/// - `NEXT_IDLE_US`: earliest `idle.front().0 + IDLE_US` (`u64::MAX` when empty)
static HAS_IMMEDIATE: AtomicBool = AtomicBool::new(false);
static HAS_GEOMETRY_MAPS: AtomicBool = AtomicBool::new(false);
static HAS_GPU_WRITTEN_GEOMETRY_MAPS: AtomicBool = AtomicBool::new(false);
static NEXT_IDLE_US: AtomicU64 = AtomicU64::new(u64::MAX);

/// Whether read-only `Class::Geometry` tile mappings may execute directly on
/// `copy_queue`. Wine/vkd3d and Windows AMD (R5: keep AMD gated until verified
/// with D3D12 Debug Layer on RDNA 2/3/4 8-12 GB hardware) stay on `GRAPHICS`.
#[inline]
fn geo_maps_use_copy_queue(on_wine: bool, is_amd: bool) -> bool {
    !on_wine && !is_amd
}

/// Whether a single `to_map` entry should be routed onto `copy_queue` rather
/// than `GRAPHICS`. Reserved geometry buffers that shaders UAV-write stay on
/// `GRAPHICS` (ordered behind UAV writes) to uphold D3D12 simultaneous-write
/// validity across queues.
#[inline]
fn route_geometry_map_to_copy(geo_maps_on_copy: bool, class: Class, gpu_written: bool) -> bool {
    geo_maps_on_copy && class == Class::Geometry && !gpu_written
}

fn sync_pending(r: &Registry) {
    let immediate = !r.to_map.is_empty() || !r.dead.is_empty();
    let mut geo_maps = false;
    let mut gpu_written_geo_maps = false;
    for &(id, _) in &r.to_map {
        if let Some(e) = r.buffers.get(&id)
            && e.class == Class::Geometry
        {
            geo_maps = true;
            if e.gpu_written {
                gpu_written_geo_maps = true;
                break;
            }
        }
    }
    let next_idle = r.idle.front().map_or(u64::MAX, |&(at, _, _)| at.saturating_add(IDLE_US));
    HAS_GEOMETRY_MAPS.store(geo_maps, Ordering::Release);
    HAS_GPU_WRITTEN_GEOMETRY_MAPS.store(gpu_written_geo_maps, Ordering::Release);
    NEXT_IDLE_US.store(next_idle, Ordering::Release);
    HAS_IMMEDIATE.store(immediate, Ordering::Release);
}

#[inline]
fn pending_ready(immediate: bool, next_idle: u64, now_us: u64) -> bool {
    immediate || now_us >= next_idle
}

/// Lock-free check for sparse tile mappings, dead buffers, or expired idle unmaps.
pub(crate) fn has_pending() -> bool {
    let immediate = HAS_IMMEDIATE.load(Ordering::Acquire);
    if immediate {
        return true;
    }
    let next_idle = NEXT_IDLE_US.load(Ordering::Acquire);
    next_idle != u64::MAX && pending_ready(false, next_idle, crate::host::now_us())
}

/// Lock-free check for pending `Class::Geometry` tile mappings that will
/// execute on `GRAPHICS` (and therefore require `copy_queue.Wait(&tiles_fence)`
/// before subsequent piece uploads): all geometry maps on Wine/AMD, and
/// `gpu_written` geometry maps on native Windows non-AMD GPUs.
pub(crate) fn has_graphics_geometry_maps(host: &crate::host::Host) -> bool {
    if geo_maps_use_copy_queue(crate::host::on_wine(), host.is_amd()) {
        HAS_GPU_WRITTEN_GEOMETRY_MAPS.load(Ordering::Acquire)
    } else {
        HAS_GEOMETRY_MAPS.load(Ordering::Acquire)
    }
}

/// The device's tiled resources tier, asked once (-1: not yet).
static TIER: AtomicI32 = AtomicI32::new(-1);

/// Per [`Class`]: reserved buffers alive, their bytes, bytes of chunks with memory, chunks
/// mapped; buffers made whole in place of reserved ones and spans refused for want of heap
/// memory, since the start; chunks mapped and unmapped since the last report.
static BUFFERS: [AtomicU64; CLASSES] = [const { AtomicU64::new(0) }; CLASSES];
static RESERVED: [AtomicU64; CLASSES] = [const { AtomicU64::new(0) }; CLASSES];
static HELD: [AtomicU64; CLASSES] = [const { AtomicU64::new(0) }; CLASSES];
static MAPPED: [AtomicU64; CLASSES] = [const { AtomicU64::new(0) }; CLASSES];
static WHOLE: [AtomicU64; CLASSES] = [const { AtomicU64::new(0) }; CLASSES];
static REFUSED: [AtomicU64; CLASSES] = [const { AtomicU64::new(0) }; CLASSES];
static MAPS: [AtomicU64; CLASSES] = [const { AtomicU64::new(0) }; CLASSES];
static UNMAPS: [AtomicU64; CLASSES] = [const { AtomicU64::new(0) }; CLASSES];

/// The device's tiled resources tier (0 where it is not known).
fn tier(device: &ID3D12Device) -> i32 {
    let known = TIER.load(Ordering::Relaxed);
    if known >= 0 {
        return known;
    }
    let mut options = D3D12_FEATURE_DATA_D3D12_OPTIONS::default();
    // SAFETY: a plain query into a struct of its size.
    let asked = unsafe {
        device.CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, (&raw mut options).cast(), size_of_val(&options) as u32)
    };
    let mut tier = if asked.is_ok() { options.TiledResourcesTier.0 } else { 0 };
    // `LARP_RT_WHOLE`: the buffers are made whole whatever the device has, for a frame
    // capture: a replay builds the structures again in buffers it maps itself, and one of a
    // capture with reserved buffers stopped the card in a structure build (NVIDIA Nsight
    // Graphics 2026.4 under Proton; whether the mappings are why is not shown).
    // `LARP_WINE_NO_SPARSE` (on by default under Wine; `=0` turns it off): no reserved
    // buffers. A session on an RTX 5070 Ti (driver 620.73, Proton + vkd3d) ended with the
    // whole PC down, the kernel saying `intermapRegisterDmaMapping: Failed to insert new
    // mapping node` and `gpu_vaspace.c:1846/4155` asserts: the GPU virtual address space
    // map/unmap paths that vkd3d's sparse binding (UpdateTileMappings -> vkQueueBindSparse)
    // drives at every chunk map/unmap. Whole buffers take no such path.
    let no_sparse = match std::env::var("LARP_WINE_NO_SPARSE") {
        Ok(v) => v != "0",
        Err(_) => crate::host::on_wine(),
    };
    if tier >= D3D12_TILED_RESOURCES_TIER_1.0 && no_sparse {
        tracing::warn!(
            tier,
            "LARP_WINE_NO_SPARSE: no reserved buffers (NVIDIA GPU VA mapping crash under Wine); ray tracing's \
             structure memory, positions' pool and streamed geometry's buffers are made whole (LARP_WINE_NO_SPARSE=0 to undo)"
        );
        tier = 0;
        TIER.store(tier, Ordering::Relaxed);
        return tier;
    }
    if tier >= D3D12_TILED_RESOURCES_TIER_1.0 && larp_core::switch::on("LARP_RT_WHOLE") {
        tracing::info!(
            tier,
            "LARP_RT_WHOLE: ray tracing's structure memory and positions' pool are made whole although the host \
             device has tiled resources"
        );
        tier = 0;
        TIER.store(tier, Ordering::Relaxed);
        return tier;
    }
    TIER.store(tier, Ordering::Relaxed);
    if tier < D3D12_TILED_RESOURCES_TIER_1.0 {
        tracing::warn!(
            tier,
            "no tiled resources on the host device: ray tracing's structure memory and positions' pool and the buffers of \
             streamed geometry are made whole"
        );
    } else {
        tracing::info!(
            tier,
            "tiled resources on the host device: ray tracing's structure memory and positions' pool are reserved buffers, \
             mapped where they are used; the buffers of streamed geometry too from tier 2"
        );
    }
    tier
}

/// A buffer of `class` was made whole where a reserved one was asked for (counted).
pub(crate) fn whole(class: Class) {
    WHOLE[class as usize].fetch_add(1, Ordering::Relaxed);
}

/// Round a non-empty byte width up to whole chunks without overflowing.
fn round_up_to_chunk(size: u64, chunk: u64) -> Option<u64> {
    if chunk == 0 {
        return None;
    }
    let size = size.max(1);
    let remainder = size % chunk;
    if remainder == 0 {
        Some(size)
    } else {
        size.checked_add(chunk - remainder)
    }
}

/// The inclusive chunk range touched by a byte span, clamped to the buffer.
fn span_chunks(width: u64, chunk: u64, at: u64, len: u64) -> Option<(u32, u32)> {
    if chunk == 0 || at >= width {
        return None;
    }
    // A zero-length use still holds the byte at `at`. Saturation makes an
    // oversized range cover the remaining buffer instead of wrapping back
    // to an earlier chunk.
    let end = at.saturating_add(len.max(1)).min(width);
    Some(((at / chunk) as u32, ((end - 1) / chunk) as u32))
}

/// Dedicated VRAM threshold for committing streamed geometry buffers whole:
/// 14 GiB.
///
/// Using 14 GiB instead of an exact `16 << 30` includes 16 GB GPUs whose
/// driver/OS reserves a few dozen MiB (for example, cards reporting ~16,064 to
/// 16,338 MiB instead of 16,384 MiB), while keeping 8–12 GB GPUs on sparse
/// tile-mapped buffers.
const GEOMETRY_WHOLE_VRAM: u64 = 14 << 30;

/// Whether an adapter with `dedicated_vram` bytes has enough dedicated VRAM to
/// commit streamed geometry buffers whole instead of tile-mapping them.
#[inline]
pub(crate) fn geometry_whole_fits(dedicated_vram: u64) -> bool {
    dedicated_vram >= GEOMETRY_WHOLE_VRAM
}

/// Executes the lock-drop tile acquisition loop for a sparse chunk span:
/// `probe_or_commit` inspects `lock` with any already-allocated tiles (`ready`).
/// If `ready` covers all missing chunks, it installs them, increments `users`,
/// leaves any unused excess in `ready`, and returns `Ok(true)` (or `Ok(false)`
/// if the buffer vanished). Otherwise it returns `Err(additional_needed)` and
/// `lock` is released before `alloc_tile` runs. Leftover or aborted tiles are
/// ALWAYS dropped strictly after `lock` is released.
fn acquire_tiles_outside_lock<S, T>(
    lock: &Mutex<S>,
    mut probe_or_commit: impl FnMut(&mut S, &mut Vec<T>) -> Result<bool, usize>,
    mut alloc_tile: impl FnMut() -> Option<T>,
) -> Option<bool> {
    let mut ready: Vec<T> = Vec::new();
    loop {
        let additional = {
            let mut guard = lock.lock().unwrap_or_else(|e| e.into_inner());
            match probe_or_commit(&mut guard, &mut ready) {
                Ok(committed) => {
                    drop(guard);
                    drop(ready);
                    return Some(committed);
                }
                Err(needed) => needed,
            }
        };
        for _ in 0..additional {
            match alloc_tile() {
                Some(tile) => ready.push(tile),
                None => {
                    drop(ready);
                    return None;
                }
            }
        }
    }
}

impl Sparse {
    /// A reserved buffer of `size` bytes (on `chunk`, whole tiles) starting in `state`, with
    /// unordered access, nothing mapped. `None` below the tiled resources tier its class needs
    /// ([`Class::tier`]), for streamed geometry on GPUs with at least 14 GiB dedicated VRAM, or
    /// where it cannot be made (said once): the caller makes the buffer whole.
    pub(crate) fn new(size: u64, chunk: u64, state: D3D12_RESOURCE_STATES, class: Class) -> Option<Arc<Sparse>> {
        let host = crate::host::host()?;
        // Streamed geometry on a card with >= 14 GiB dedicated VRAM: commit
        // whole in VRAM instead of tile-mapping. Each `UpdateTileMappings` on
        // the graphics queue stalls the copy queue (`Host::copies_behind_tiles`),
        // causing streaming hitches; `pieces` commits a DEFAULT VRAM buffer
        // whole when `None` is returned (zero system RAM commit).
        if class == Class::Geometry {
            let vram = host.adapter_memory();
            if geometry_whole_fits(vram) {
                static SAID: std::sync::Once = std::sync::Once::new();
                SAID.call_once(|| {
                    tracing::info!(
                        vram_mb = vram >> 20,
                        "streamed geometry: buffers committed whole in VRAM, not tile-mapped \
                         (dedicated VRAM >= 14 GiB)"
                    );
                });
                return None;
            }
        }
        if tier(&host.device) < class.tier() || chunk == 0 || !chunk.is_multiple_of(TILE) {
            return None;
        }
        let width = round_up_to_chunk(size, chunk)?;
        if width / chunk > u64::from(u32::MAX) {
            return None;
        }
        let desc = D3D12_RESOURCE_DESC {
            Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
            Width: width,
            Height: 1,
            DepthOrArraySize: 1,
            MipLevels: 1,
            SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
            Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
            Flags: D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            ..Default::default()
        };
        let mut made: Option<ID3D12Resource> = None;
        // SAFETY: plain creation of a buffer.
        let r = unsafe { host.device.CreateReservedResource(&desc, state, None, &mut made) };
        let Some(resource) = r.as_ref().ok().and(made) else {
            static SAID: std::sync::Once = std::sync::Once::new();
            SAID.call_once(|| {
                tracing::warn!(error = ?r.err(), size, "a reserved buffer could not be made: made whole instead (said once)");
            });
            return None;
        };
        let id = {
            let mut r = registry();
            let id = r.next;
            r.next += 1;
            r.buffers.insert(
                id,
                Entry {
                    resource: resource.clone(),
                    chunk,
                    width,
                    class,
                    gpu_written: false,
                    chunks: BTreeMap::new(),
                    dead: false,
                },
            );
            id
        };
        BUFFERS[class as usize].fetch_add(1, Ordering::Relaxed);
        RESERVED[class as usize].fetch_add(width, Ordering::Relaxed);
        Some(Arc::new(Sparse { id, resource, width, chunk, class, gpu_written: AtomicBool::new(false) }))
    }

    /// Marks this reserved buffer as shader-writable (`pieces::gpu_written`),
    /// locking `SPARSE` at most once for the lifetime of the buffer so future
    /// `Class::Geometry` tile mappings stay on `GRAPHICS` (ordered behind
    /// `GRAPHICS`/`COMPUTE` UAV writes) instead of racing on `copy_queue`.
    pub(crate) fn mark_gpu_written(&self) {
        if !self.gpu_written.swap(true, Ordering::AcqRel) {
            let mut r = registry();
            if let Some(e) = r.buffers.get_mut(&self.id) {
                e.gpu_written = true;
                sync_pending(&r);
            }
        }
    }

    /// The buffer (its width the size asked for, on its chunk).
    pub(crate) fn resource(&self) -> &ID3D12Resource {
        &self.resource
    }

    /// A span of the `len` bytes at `at` (from its start): every chunk they touch counts a user
    /// more, and one with no memory takes a piece of a heap now. `None` (counted, said once)
    /// where a piece cannot be had: nothing is taken. `None` too for bytes past its end (not
    /// reached: its users' ranges lie in it).
    ///
    /// `SPARSE` protects the chunk table only: tile heap allocations (`heaps::tiles`, which
    /// may invoke a 128 MiB `CreateHeap`) and drops of unused raced tiles run strictly outside
    /// `SPARSE` so `sparse::send()` on the submit thread is never blocked by heap creation.
    pub(crate) fn span(self: &Arc<Self>, at: u64, len: u64) -> Option<Span> {
        let (first, last) = span_chunks(self.width, self.chunk, at, len)?;
        let host = crate::host::host()?;
        let committed = acquire_tiles_outside_lock(
            &SPARSE,
            |r, ready| {
                let Registry { buffers, to_map, .. } = r;
                let Some(entry) = buffers.get_mut(&self.id) else {
                    return Ok(false);
                };
                let missing = (first..=last).filter(|c| !entry.chunks.contains_key(c)).count();
                if missing > ready.len() {
                    return Err(missing - ready.len());
                }
                for c in first..=last {
                    if let Some(k) = entry.chunks.get_mut(&c) {
                        k.users += 1;
                        k.idle_at = None;
                    } else {
                        let tiles = ready.pop().expect("ready.len() >= missing checked above");
                        entry.chunks.insert(c, Chunk { users: 1, tiles, mapped: false, idle_at: None });
                        to_map.insert((self.id, c));
                        HELD[self.class as usize].fetch_add(self.chunk, Ordering::Relaxed);
                    }
                }
                sync_pending(r);
                Ok(true)
            },
            || crate::heaps::tiles(&host.device, crate::heaps::Kind::Card, self.class.pool(), self.chunk),
        );
        match committed {
            Some(true) => Some(Span { sparse: self.clone(), first, last }),
            Some(false) => None,
            None => {
                REFUSED[self.class as usize].fetch_add(1, Ordering::Relaxed);
                static SAID: std::sync::Once = std::sync::Once::new();
                SAID.call_once(|| {
                    tracing::warn!(
                        bytes = self.chunk,
                        "no heap memory for a chunk of a reserved buffer: what would use it is refused (said once, \
                         counted)"
                    );
                });
                None
            }
        }
    }
}

impl Drop for Sparse {
    /// Its chunks that are not mapped give their pieces back now; those mapped are mapped to
    /// NULL at the next [`send`], and the buffer goes then. (No span of it is left: each holds
    /// it.)
    fn drop(&mut self) {
        let ended = {
            let mut r = registry();
            let Some(entry) = r.buffers.get_mut(&self.id) else { return };
            let before = entry.chunks.len() as u64;
            entry.chunks.retain(|_, k| k.mapped);
            let freed = before - entry.chunks.len() as u64;
            HELD[self.class as usize].fetch_sub(freed * self.chunk, Ordering::Relaxed);
            let ended_res = if entry.chunks.is_empty() {
                RESERVED[self.class as usize].fetch_sub(self.width, Ordering::Relaxed);
                BUFFERS[self.class as usize].fetch_sub(1, Ordering::Relaxed);
                r.buffers.remove(&self.id).map(|e| e.resource)
            } else {
                entry.dead = true;
                r.dead.push(self.id);
                None
            };
            r.to_map.retain(|&(id, _)| id != self.id);
            sync_pending(&r);
            ended_res
        };
        // (a submission running now may have used it)
        if let Some(resource) = ended {
            crate::host::retire_release(0, resource);
        }
    }
}

impl Span {
    /// Its chunks: the buffer's id, the first and the last.
    pub(crate) fn chunks(&self) -> (u64, u32, u32) {
        (self.sparse.id, self.first, self.last)
    }
}

impl Drop for Span {
    fn drop(&mut self) {
        release(&mut registry(), self.sparse.id, self.first, self.last);
    }
}

/// Chunks `first` to `last` of buffer `id` count a user less (under [`SPARSE`]'s lock). One
/// left with none gives its piece back if it is not mapped (nothing on a queue maps it), else
/// stands idle from now.
fn release(r: &mut Registry, id: u64, first: u32, last: u32) {
    let Registry { buffers, to_map, idle, .. } = r;
    let Some(entry) = buffers.get_mut(&id) else { return };
    let now = crate::host::now_us();
    for c in first..=last {
        let Some(k) = entry.chunks.get_mut(&c) else { continue };
        k.users = k.users.saturating_sub(1);
        if k.users > 0 {
            continue;
        }
        if k.mapped {
            k.idle_at = Some(now);
            idle.push_back((now, id, c));
        } else {
            entry.chunks.remove(&c);
            to_map.remove(&(id, c));
            HELD[entry.class as usize].fetch_sub(entry.chunk, Ordering::Relaxed);
        }
    }
    sync_pending(r);
}

/// A mapping to send: tiles of `resource` from `tile`, `tiles` of them, to a heap's tiles from
/// the second of `heap`, or to NULL.
pub(crate) struct Op {
    class: Class,
    resource: ID3D12Resource,
    tile: u32,
    tiles: u32,
    heap: Option<(ID3D12Heap, u32)>,
}

/// The buffers' queue operations, ahead of the lists of the submission being prepared
/// (`Host::submit`, under the submission lock): every taken chunk mapped; every chunk idle for
/// [`IDLE_US`], and every mapped chunk of a buffer that ended, mapped to NULL, its piece going
/// back once this submission has finished (and an ended buffer with it).
pub(crate) fn send(host: &crate::host::Host) {
    if !has_pending() {
        return;
    }
    let now = crate::host::now_us();
    let geo_maps_on_copy = geo_maps_use_copy_queue(crate::host::on_wine(), host.is_amd());
    let (mut gfx_maps, mut geo_copy_maps, mut unmaps) = (Vec::new(), Vec::new(), Vec::new());
    // Whether a geometry chunk is mapped on GRAPHICS (Wine, AMD, or gpu_written buffer).
    let mut geometry_gfx_map = false;
    // Whether a `gpu_written` geometry buffer is being mapped on GRAPHICS (must
    // also order behind in-flight COMPUTE UAV writes before `UpdateTileMappings`).
    let mut geometry_gpu_written_map = false;
    // Whether a geometry chunk is unmapped on GRAPHICS.
    let mut geometry_unmap = false;
    // Whether any geometry chunk is updated on GRAPHICS (needs ordering behind copy queue).
    let mut geometry_gfx_any = false;
    let mut back: Vec<crate::heaps::Tiles> = Vec::new();
    let mut ended: Vec<ID3D12Resource> = Vec::new();
    {
        let mut r = registry();
        let Registry { buffers, to_map, idle, dead, .. } = &mut *r;
        for (id, c) in std::mem::take(to_map) {
            let Some(e) = buffers.get_mut(&id) else { continue };
            let Some(k) = e.chunks.get_mut(&c) else { continue };
            if k.mapped {
                continue;
            }
            k.mapped = true;
            let tiles = (e.chunk / TILE) as u32;
            let op = Op {
                class: e.class,
                resource: e.resource.clone(),
                tile: c * tiles,
                tiles,
                heap: Some((k.tiles.heap().clone(), (k.tiles.at() / TILE) as u32)),
            };
            if route_geometry_map_to_copy(geo_maps_on_copy, e.class, e.gpu_written) {
                geo_copy_maps.push(op);
            } else {
                geometry_gfx_map |= e.class == Class::Geometry;
                geometry_gfx_any |= e.class == Class::Geometry;
                geometry_gpu_written_map |= e.class == Class::Geometry && e.gpu_written;
                gfx_maps.push(op);
            }
            MAPPED[e.class as usize].fetch_add(1, Ordering::Relaxed);
            MAPS[e.class as usize].fetch_add(1, Ordering::Relaxed);
        }
        while let Some(&(at, id, c)) = idle.front() {
            if at + IDLE_US > now {
                break;
            }
            idle.pop_front();
            let Some(e) = buffers.get_mut(&id).filter(|e| !e.dead) else { continue };
            if !e.chunks.get(&c).is_some_and(|k| k.mapped && k.users == 0 && k.idle_at == Some(at)) {
                continue;
            }
            let Some(k) = e.chunks.remove(&c) else { continue };
            geometry_unmap |= e.class == Class::Geometry;
            geometry_gfx_any |= e.class == Class::Geometry;
            let tiles = (e.chunk / TILE) as u32;
            unmaps.push(Op { class: e.class, resource: e.resource.clone(), tile: c * tiles, tiles, heap: None });
            back.push(k.tiles);
            let class = e.class as usize;
            MAPPED[class].fetch_sub(1, Ordering::Relaxed);
            UNMAPS[class].fetch_add(1, Ordering::Relaxed);
            HELD[class].fetch_sub(e.chunk, Ordering::Relaxed);
        }
        for id in std::mem::take(dead) {
            let Some(e) = buffers.remove(&id) else { continue };
            let (tiles, class) = ((e.chunk / TILE) as u32, e.class as usize);
            if !e.chunks.is_empty() {
                geometry_unmap |= e.class == Class::Geometry;
                geometry_gfx_any |= e.class == Class::Geometry;
            }
            for (c, k) in e.chunks {
                unmaps.push(Op { class: e.class, resource: e.resource.clone(), tile: c * tiles, tiles, heap: None });
                back.push(k.tiles);
                MAPPED[class].fetch_sub(1, Ordering::Relaxed);
                UNMAPS[class].fetch_add(1, Ordering::Relaxed);
                HELD[class].fetch_sub(e.chunk, Ordering::Relaxed);
            }
            RESERVED[class].fetch_sub(e.width, Ordering::Relaxed);
            BUFFERS[class].fetch_sub(1, Ordering::Relaxed);
            ended.push(e.resource);
        }
        sync_pending(&r);
    }
    // Order graphics-queue sparse geometry updates behind earlier copy-queue
    // writes to the same reserved buffers (D3D12 Debug Layer message 1047).
    if geometry_gfx_any && tiles_after_copies() {
        host.tiles_behind_copies();
    }
    if !unmaps.is_empty() {
        host.tiles_send(true, &mut unmaps, 2);
    }
    if !gfx_maps.is_empty() {
        host.tiles_send(geometry_gpu_written_map, &mut gfx_maps, u8::from(geometry_gpu_written_map));
    }
    // Signal `tiles_fence` on GRAPHICS after Wine-path geometry maps OR native
    // Windows geometry unmaps so subsequent copy-queue maps/copies run after them.
    if geometry_gfx_map || (geo_maps_on_copy && geometry_unmap) {
        host.geometry_tiles_sent();
    }
    // On native Windows, map streamed geometry tiles directly on `copy_queue`:
    // FIFO-ordered behind earlier copy writes and ahead of following piece copies
    // with zero GRAPHICS->COPY->GRAPHICS ping-pong stall.
    if !geo_copy_maps.is_empty() {
        host.copy_tiles_send(|queue| {
            for op in &geo_copy_maps {host.r3_copy(op.resource.as_raw() as usize, 1);}
            update(queue, &mut geo_copy_maps)
        });
    }
    // The buffers before their pieces: no buffer left maps a piece given back.
    if !back.is_empty() || !ended.is_empty() {
        crate::host::retire_release(0, (ended, back));
    }
}

/// `LARP_TILES_AFTER_COPIES`: on by default; `0`/`off`/`false`/`no` disables ordering
/// sparse geometry `UpdateTileMappings` behind pending copy-queue uploads.
fn tiles_after_copies_for(env: Option<&str>) -> bool {
    match env.map(str::trim) {
        None | Some("") => true,
        Some(s)
            if s == "0"
                || s.eq_ignore_ascii_case("off")
                || s.eq_ignore_ascii_case("false")
                || s.eq_ignore_ascii_case("no") =>
        {
            false
        }
        Some(_) => true,
    }
}

fn tiles_after_copies() -> bool {
    static ON: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    *ON.get_or_init(|| tiles_after_copies_for(std::env::var("LARP_TILES_AFTER_COPIES").ok().as_deref()))
}

/// `ops` on `queue`: one `UpdateTileMappings` a buffer and heap (to NULL: a buffer).
pub(crate) fn report_maps(h:&crate::host::Host, ops:&[Op], mode:u8) {
    for op in ops { h.r3_map(&op.resource,op.tile,op.tiles,mode,op.class as u32); }
}
pub(crate) fn update(queue: &ID3D12CommandQueue, ops: &mut [Op]) {
    let key = |o: &Op| (o.resource.as_raw() as usize, o.heap.as_ref().map_or(0, |h| h.0.as_raw() as usize));
    ops.sort_by_key(key);
    for group in ops.chunk_by(|a, b| key(a) == key(b)) {
        let coords: Vec<D3D12_TILED_RESOURCE_COORDINATE> =
            group.iter().map(|o| D3D12_TILED_RESOURCE_COORDINATE { X: o.tile, Y: 0, Z: 0, Subresource: 0 }).collect();
        let sizes: Vec<D3D12_TILE_REGION_SIZE> =
            group.iter().map(|o| D3D12_TILE_REGION_SIZE { NumTiles: o.tiles, UseBox: false.into(), ..Default::default() }).collect();
        let flags: Vec<D3D12_TILE_RANGE_FLAGS> = group
            .iter()
            .map(|o| if o.heap.is_some() { D3D12_TILE_RANGE_FLAG_NONE } else { D3D12_TILE_RANGE_FLAG_NULL })
            .collect();
        let offsets: Vec<u32> = group.iter().map(|o| o.heap.as_ref().map_or(0, |h| h.1)).collect();
        let counts: Vec<u32> = group.iter().map(|o| o.tiles).collect();
        let n = group.len() as u32;
        // SAFETY: our queue, a live reserved buffer and heap; arrays of `n` each; the regions lie
        // in the buffer and the heap ranges in the heap (pieces of it).
        unsafe {
            queue.UpdateTileMappings(
                &group[0].resource,
                n,
                Some(coords.as_ptr()),
                Some(sizes.as_ptr()),
                group[0].heap.as_ref().map(|h| &h.0),
                n,
                Some(flags.as_ptr()),
                Some(offsets.as_ptr()),
                Some(counts.as_ptr()),
                D3D12_TILE_MAPPING_FLAG_NONE,
            );
        }
    }
}

/// A class's counts for the ray-tracing report.
#[cfg(feature = "diagnostics")]
pub(crate) struct Counts {
    /// The device's tiled resources tier (0: none, or not asked yet).
    pub(crate) tier: i32,
    /// Reserved buffers alive, their bytes, bytes with memory (chunks taken or mapped), chunks
    /// mapped.
    pub(crate) buffers: u64,
    pub(crate) reserved: u64,
    pub(crate) held: u64,
    pub(crate) mapped: u64,
    /// Since the start: buffers made whole in place of reserved ones, spans refused for want
    /// of heap memory.
    pub(crate) whole: u64,
    pub(crate) refused: u64,
    /// Since the last report: chunks mapped, unmapped.
    pub(crate) maps: u64,
    pub(crate) unmaps: u64,
}

/// [`Counts`] of `class` (the report takes those since the last).
#[cfg(feature = "diagnostics")]
pub(crate) fn counts(class: Class) -> Counts {
    let i = class as usize;
    let get = |a: &[AtomicU64; CLASSES]| a[i].load(Ordering::Relaxed);
    Counts {
        tier: TIER.load(Ordering::Relaxed).max(0),
        buffers: get(&BUFFERS),
        reserved: get(&RESERVED),
        held: get(&HELD),
        mapped: get(&MAPPED),
        whole: get(&WHOLE),
        refused: get(&REFUSED),
        maps: MAPS[i].swap(0, Ordering::Relaxed),
        unmaps: UNMAPS[i].swap(0, Ordering::Relaxed),
    }
}

#[cfg(test)]
mod span_tests {
    use super::{geometry_whole_fits, round_up_to_chunk, span_chunks, tiles_after_copies_for};

    #[test]
    fn tiles_after_copies_defaults_on_and_accepts_off_words() {
        assert!(tiles_after_copies_for(None));
        assert!(tiles_after_copies_for(Some("")));
        assert!(tiles_after_copies_for(Some("1")));
        assert!(tiles_after_copies_for(Some("on")));
        for off in ["0", "off", "OFF", "false", "no", " 0 "] {
            assert!(!tiles_after_copies_for(Some(off)), "{off:?}");
        }
    }

    #[test]
    fn geometry_whole_threshold_includes_16gb_cards_with_os_reserve_and_excludes_12gb() {
        // Unknown (0), 8 GB, and 12 GB cards stay sparse/tiled.
        assert!(!geometry_whole_fits(0));
        assert!(!geometry_whole_fits(8 << 30));
        assert!(!geometry_whole_fits(12 << 30));
        assert!(!geometry_whole_fits((14 << 30) - 1));
        // 14 GiB boundary and 16 GB cards with slightly < 16,384 MiB reported VRAM.
        assert!(geometry_whole_fits(14 << 30));
        assert!(geometry_whole_fits(16_064 << 20));
        assert!(geometry_whole_fits(16_338 << 20));
        assert!(geometry_whole_fits(24 << 30));
    }

    #[test]
    fn rounds_nonempty_width_without_overflow() {
        assert_eq!(round_up_to_chunk(0, 4), Some(4));
        assert_eq!(round_up_to_chunk(4, 4), Some(4));
        assert_eq!(round_up_to_chunk(5, 4), Some(8));
        assert_eq!(round_up_to_chunk(u64::MAX, 4), None);
        assert_eq!(round_up_to_chunk(1, 0), None);
    }

    #[test]
    fn span_uses_one_byte_for_zero_length_and_clamps_to_width() {
        assert_eq!(span_chunks(16, 4, 3, 0), Some((0, 0)));
        assert_eq!(span_chunks(16, 4, 3, 2), Some((0, 1)));
        assert_eq!(span_chunks(16, 4, 12, 100), Some((3, 3)));
        assert_eq!(span_chunks(16, 4, 16, 1), None);
    }

    #[test]
    fn overflowing_span_end_saturates_at_buffer_end() {
        assert_eq!(span_chunks(16, 4, 15, u64::MAX), Some((3, 3)));
        assert_eq!(span_chunks(16, 4, 8, u64::MAX), Some((2, 3)));
    }

    #[test]
    fn acquire_tiles_releases_lock_during_allocation_and_drops_raced_spares_unlocked() {
        use std::collections::BTreeMap;
        use std::sync::atomic::{AtomicUsize, Ordering};
        use std::sync::{Arc, Barrier, Mutex};

        use super::acquire_tiles_outside_lock;

        struct FakeTile {
            lock: Arc<Mutex<BTreeMap<u32, u32>>>,
            dropped_unlocked: Arc<AtomicUsize>,
        }
        impl Drop for FakeTile {
            fn drop(&mut self) {
                if self.lock.try_lock().is_ok() {
                    self.dropped_unlocked.fetch_add(1, Ordering::Relaxed);
                }
            }
        }

        let chunks = Arc::new(Mutex::new(BTreeMap::<u32, u32>::new()));
        let dropped_unlocked = Arc::new(AtomicUsize::new(0));
        let in_alloc = Arc::new(Barrier::new(2));
        let first_done = Arc::new(Barrier::new(2));

        // Thread 1 wants chunks 0..=1, blocks inside alloc while thread 2 acquires
        // the lock and installs chunk 0, proving (a) lock is not held during alloc
        // and (b) thread 1 drops its 1 leftover raced tile strictly outside lock.
        let c1 = chunks.clone();
        let d1 = dropped_unlocked.clone();
        let ia1 = in_alloc.clone();
        let fd1 = first_done.clone();
        let mut alloc_calls = 0usize;
        let t1 = std::thread::spawn(move || {
            acquire_tiles_outside_lock(
                &c1,
                |map, ready| {
                    let missing = (0u32..=1).filter(|c| !map.contains_key(c)).count();
                    if missing > ready.len() {
                        return Err(missing - ready.len());
                    }
                    for c in 0u32..=1 {
                        if let Some(users) = map.get_mut(&c) {
                            *users += 1;
                        } else {
                            let tile = ready.pop().unwrap();
                            std::mem::forget(tile);
                            map.insert(c, 1);
                        }
                    }
                    Ok(true)
                },
                || {
                    alloc_calls += 1;
                    if alloc_calls == 1 {
                        ia1.wait();
                        fd1.wait();
                    }
                    Some(FakeTile { lock: c1.clone(), dropped_unlocked: d1.clone() })
                },
            )
        });

        in_alloc.wait();
        // Acquire the lock while t1 is inside alloc (would deadlock if lock were held)
        // and pre-populate chunk 0 to force a race with t1's pre-allocated tiles.
        {
            let mut map = chunks.lock().unwrap();
            map.insert(0, 1);
        }
        first_done.wait();

        assert_eq!(t1.join().unwrap(), Some(true));
        let map = chunks.lock().unwrap();
        assert_eq!(map.get(&0), Some(&2));
        assert_eq!(map.get(&1), Some(&1));
        drop(map);
        assert_eq!(dropped_unlocked.load(Ordering::Relaxed), 1);
    }

    #[test]
    fn acquire_tiles_retries_after_eviction_and_cleans_up_on_oom() {
        use std::collections::BTreeMap;
        use std::sync::atomic::{AtomicUsize, Ordering};
        use std::sync::{Arc, Mutex};

        use super::acquire_tiles_outside_lock;

        // Eviction race: chunk 0 exists on first probe, vanishes while unlocked, loop allocates delta.
        let chunks = Arc::new(Mutex::new(BTreeMap::from([(0u32, 0u32)])));
        let evicted = Arc::new(std::sync::atomic::AtomicBool::new(false));
        let mut made = 0usize;
        let res = acquire_tiles_outside_lock(
            &chunks,
            |map, ready| {
                let missing = (0u32..=1).filter(|c| !map.contains_key(c)).count();
                if missing > ready.len() {
                    return Err(missing - ready.len());
                }
                for c in 0u32..=1 {
                    if let Some(u) = map.get_mut(&c) {
                        *u += 1;
                    } else {
                        ready.pop().unwrap();
                        map.insert(c, 1);
                    }
                }
                Ok(true)
            },
            || {
                made += 1;
                if !evicted.swap(true, Ordering::Relaxed) {
                    // Simulate `sparse::send` evicting idle chunk 0 while unlocked.
                    chunks.lock().unwrap().remove(&0);
                }
                Some(())
            },
        );
        assert_eq!(res, Some(true));
        assert_eq!(made, 2);
        assert_eq!(*chunks.lock().unwrap(), BTreeMap::from([(0, 1), (1, 1)]));

        // OOM on second tile: first tile is dropped strictly outside lock and map stays empty.
        let empty = Arc::new(Mutex::new(BTreeMap::<u32, u32>::new()));
        let dropped_unlocked = Arc::new(AtomicUsize::new(0));
        struct OomTile(Arc<Mutex<BTreeMap<u32, u32>>>, Arc<AtomicUsize>);
        impl Drop for OomTile {
            fn drop(&mut self) {
                if self.0.try_lock().is_ok() {
                    self.1.fetch_add(1, Ordering::Relaxed);
                }
            }
        }
        let mut n = 0usize;
        let oom = acquire_tiles_outside_lock(
            &empty,
            |map, ready| {
                let missing = (0u32..=1).filter(|c| !map.contains_key(c)).count();
                if missing > ready.len() {
                    return Err(missing - ready.len());
                }
                Ok(true)
            },
            || {
                n += 1;
                if n == 1 {
                    Some(OomTile(empty.clone(), dropped_unlocked.clone()))
                } else {
                    None
                }
            },
        );
        assert_eq!(oom, None);
        assert!(empty.lock().unwrap().is_empty());
        assert_eq!(dropped_unlocked.load(Ordering::Relaxed), 1);
    }

    #[test]
    fn pending_ready_ignores_unexpired_idle_chunks() {
        use super::{IDLE_US, pending_ready};
        assert!(!pending_ready(false, u64::MAX, 100));
        assert!(!pending_ready(false, 100 + IDLE_US, 100 + IDLE_US - 1));
        assert!(pending_ready(false, 100 + IDLE_US, 100 + IDLE_US));
        assert!(pending_ready(false, 100 + IDLE_US, 100 + IDLE_US + 50));
        assert!(pending_ready(true, u64::MAX, 0));
    }

    #[test]
    fn geometry_copy_queue_routing_gates_wine_amd_and_gpu_written_buffers() {
        use super::{Class, geo_maps_use_copy_queue, route_geometry_map_to_copy};
        // Only native Windows non-AMD enables copy-queue geometry tile maps.
        assert!(geo_maps_use_copy_queue(false, false));
        assert!(!geo_maps_use_copy_queue(true, false));
        assert!(!geo_maps_use_copy_queue(false, true));
        assert!(!geo_maps_use_copy_queue(true, true));
        // Read-only Class::Geometry uses copy_queue; UAV-written geometry and RT classes stay on GRAPHICS.
        assert!(route_geometry_map_to_copy(true, Class::Geometry, false));
        assert!(!route_geometry_map_to_copy(true, Class::Geometry, true));
        assert!(!route_geometry_map_to_copy(false, Class::Geometry, false));
        assert!(!route_geometry_map_to_copy(true, Class::Positions, false));
        assert!(!route_geometry_map_to_copy(true, Class::Structures, false));
    }

    #[test]
    #[ignore = "isolated D3D12 hardware with debug layer and tiled resources tier 2"]
    fn copy_queue_update_tile_mappings_maps_reserved_buffer_and_copies_bytes() {
        use windows::Win32::Graphics::Direct3D::D3D_FEATURE_LEVEL_12_0;
        use windows::Win32::Graphics::Direct3D12::*;
        use windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC;
        use windows::Win32::System::Threading::{CreateEventA, WaitForSingleObject};
        use windows::core::Interface;

        use windows::Win32::Graphics::Dxgi::*;

        // SAFETY: this test must be run alone to enable debug before device creation.
        unsafe {
            let mut layer: Option<ID3D12Debug> = None;
            D3D12GetDebugInterface(&mut layer).unwrap();
            layer.unwrap().EnableDebugLayer();
        }
        // SAFETY: the default adapter selection matches the host, and the DXGI
        // lookup uses the LUID of that device.
        let (device, _adapter, desc) = unsafe {
            let mut device: Option<ID3D12Device> = None;
            D3D12CreateDevice(None, D3D_FEATURE_LEVEL_12_0, &mut device).unwrap();
            let device = device.unwrap();
            let factory: IDXGIFactory4 = CreateDXGIFactory2(DXGI_CREATE_FACTORY_FLAGS(0)).unwrap();
            let adapter: IDXGIAdapter3 = factory.EnumAdapterByLuid(device.GetAdapterLuid()).unwrap();
            let desc = adapter.GetDesc1().unwrap();
            (device, adapter, desc)
        };
        assert_eq!(
            desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE.0 as u32,
            0,
            "the selected adapter must be hardware"
        );
        let description = String::from_utf16_lossy(&desc.Description);
        eprintln!("D3D12 adapter: {}", description.trim_end_matches('\0'));

        let info: ID3D12InfoQueue = device.cast().unwrap();
        let mut opts = D3D12_FEATURE_DATA_D3D12_OPTIONS::default();
        // SAFETY: the buffer matches the queried feature size.
        unsafe {
            device.CheckFeatureSupport(
                D3D12_FEATURE_D3D12_OPTIONS,
                (&raw mut opts).cast(),
                size_of_val(&opts) as u32,
            )
        }.unwrap();
        assert!(opts.TiledResourcesTier.0 >= D3D12_TILED_RESOURCES_TIER_2.0);
        // SAFETY: one mapped tile, live resources and allocators through fence completion.
        unsafe {
            let copy_queue: ID3D12CommandQueue = device
                .CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC {
                    Type: D3D12_COMMAND_LIST_TYPE_COPY,
                    ..Default::default()
                })
                .expect("create copy queue");
            let tile_bytes = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES as u64;
            let buf_desc = D3D12_RESOURCE_DESC {
                Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
                Width: tile_bytes,
                Height: 1,
                DepthOrArraySize: 1,
                MipLevels: 1,
                SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                Flags: D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                ..Default::default()
            };
            let mut reserved: Option<ID3D12Resource> = None;
            device
                .CreateReservedResource(&buf_desc, D3D12_RESOURCE_STATE_COMMON, None, &mut reserved)
                .expect("create reserved buffer");
            let reserved = reserved.unwrap();

            let mut heap: Option<ID3D12Heap> = None;
            device
                .CreateHeap(
                    &D3D12_HEAP_DESC {
                        SizeInBytes: tile_bytes,
                        Properties: D3D12_HEAP_PROPERTIES {
                            Type: D3D12_HEAP_TYPE_DEFAULT,
                            ..Default::default()
                        },
                        Alignment: tile_bytes,
                        Flags: D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
                    },
                    &mut heap,
                )
                .expect("create default heap");
            let heap = heap.unwrap();

            let mut upload: Option<ID3D12Resource> = None;
            device
                .CreateCommittedResource(
                    &D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_UPLOAD, ..Default::default() },
                    D3D12_HEAP_FLAG_NONE,
                    &D3D12_RESOURCE_DESC { Flags: D3D12_RESOURCE_FLAG_NONE, ..buf_desc },
                    D3D12_RESOURCE_STATE_GENERIC_READ,
                    None,
                    &mut upload,
                )
                .expect("create upload");
            let upload = upload.unwrap();
            let mut readback: Option<ID3D12Resource> = None;
            device
                .CreateCommittedResource(
                    &D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_READBACK, ..Default::default() },
                    D3D12_HEAP_FLAG_NONE,
                    &D3D12_RESOURCE_DESC { Flags: D3D12_RESOURCE_FLAG_NONE, ..buf_desc },
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    None,
                    &mut readback,
                )
                .expect("create readback");
            let readback = readback.unwrap();

            let mut up_ptr: *mut core::ffi::c_void = core::ptr::null_mut();
            upload.Map(0, None, Some(&mut up_ptr)).expect("map upload");
            let pattern: [u8; 256] = core::array::from_fn(|i| (i as u8).wrapping_mul(37).wrapping_add(11));
            core::ptr::copy_nonoverlapping(pattern.as_ptr(), up_ptr.cast::<u8>(), pattern.len());
            upload.Unmap(0, None);

            // Map tile directly on COPY queue, then copy upload -> reserved -> readback on the same queue.
            let coord = D3D12_TILED_RESOURCE_COORDINATE { X: 0, Y: 0, Z: 0, Subresource: 0 };
            let size = D3D12_TILE_REGION_SIZE { NumTiles: 1, UseBox: false.into(), ..Default::default() };
            let flag = D3D12_TILE_RANGE_FLAG_NONE;
            let offset = 0u32;
            let count = 1u32;
            copy_queue.UpdateTileMappings(
                &reserved,
                1,
                Some(&coord),
                Some(&size),
                Some(&heap),
                1,
                Some(&flag),
                Some(&offset),
                Some(&count),
                D3D12_TILE_MAPPING_FLAG_NONE,
            );

            let alloc: ID3D12CommandAllocator = device
                .CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY)
                .expect("create copy alloc");
            let list: ID3D12GraphicsCommandList = device
                .CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, &alloc, None)
                .expect("create copy list");
            list.CopyBufferRegion(&reserved, 0, &upload, 0, pattern.len() as u64);
            list.Close().expect("close copy list 1");
            copy_queue.ExecuteCommandLists(&[Some(list.cast().unwrap())]);

            // Second copy list reads back from the mapped reserved buffer.
            let alloc2: ID3D12CommandAllocator = device
                .CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY)
                .expect("create copy alloc 2");
            let list2: ID3D12GraphicsCommandList = device
                .CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, &alloc2, None)
                .expect("create copy list 2");
            list2.CopyBufferRegion(&readback, 0, &reserved, 0, pattern.len() as u64);
            list2.Close().expect("close copy list 2");
            copy_queue.ExecuteCommandLists(&[Some(list2.cast().unwrap())]);

            let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE).expect("fence");
            let event = CreateEventA(None, false, false, None).expect("event");
            copy_queue.Signal(&fence, 1).expect("signal");
            fence.SetEventOnCompletion(1, event).expect("set event");
            let wait = WaitForSingleObject(event, 30_000);
            windows::Win32::Foundation::CloseHandle(event).unwrap();
            assert_eq!(wait, windows::Win32::Foundation::WAIT_OBJECT_0);

            let mut rb_ptr: *mut core::ffi::c_void = core::ptr::null_mut();
            readback.Map(0, None, Some(&mut rb_ptr)).expect("map readback");
            let got = core::slice::from_raw_parts(rb_ptr.cast::<u8>(), pattern.len());
            assert_eq!(got, &pattern[..], "copy_queue UpdateTileMappings + CopyBufferRegion mismatch");
            readback.Unmap(0, None);
        }
        let mut errors = Vec::new();
        // SAFETY: snapshot reads into a sufficiently sized, aligned message buffer.
        unsafe {
            for i in 0..info.GetNumStoredMessages() {
                let mut size = 0;
                info.GetMessage(i, None, &mut size).unwrap();
                let mut buf = vec![0u64; size.div_ceil(8)];
                let ptr = buf.as_mut_ptr().cast::<D3D12_MESSAGE>();
                info.GetMessage(i, Some(ptr), &mut size).unwrap();
                let m = &*ptr;
                let bytes = std::slice::from_raw_parts(m.pDescription, m.DescriptionByteLength);
                eprintln!(
                    "severity={} id={} {}",
                    m.Severity.0,
                    m.ID.0,
                    String::from_utf8_lossy(bytes)
                );
                if m.Severity.0 <= D3D12_MESSAGE_SEVERITY_ERROR.0 {
                    errors.push(m.ID.0);
                }
            }
        }
        assert!(errors.is_empty(), "{errors:?}");
    }
}
