// Submit and streaming changes adapted from fixafail/Razor f7792a1 through 5877a47 (GPL-3.0-or-later).
// Streaming and allocation work adapted from fixafail/Razor a64bf95 + a63a53d (GPL-3.0-or-later).
//! GPU compute texture detiling for large streamed BC1–BC7 2D mips (`RZ-CPU-04`).
//!
//! Offloads 2D non-XOR tiled BC1–BC7 mip detiling (`>= 64 KiB`, `<= 16 MiB`)
//! from CPU `dstorage` workers onto trivial GPU compute waves executed directly
//! inside `Host::mips_send`. This is intended to reduce CPU detile stalls
//! (`prep` / `tex` spikes) while keeping VRAM strictly bounded via a VRAM-aware
//! 16 MiB scratch arena pool (`4 / 3 / 2 / 1` arenas by dedicated VRAM, 10 s
//! idle trim, `keep = 0` under DXGI over-budget, and zero-livelock round-robin
//! reuse on the in-order `GRAPHICS` queue).
//!
//! Adapted in spirit from `skuza-oss/vodka` `#1310` / LarpCity `#5479`
//! (`GPL-3.0-or-later`), re-engineered for Razor with wave-batched barriers
//! always enabled (zero extra env vars) and vkd3d-shader-compatible
//! `StructuredBuffer<uint>` / `RWStructuredBuffer<uint>` HLSL.

use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, Instant};

use larp_formats::texture::{Dimension, Layout, Swizzle};
use windows::Win32::Graphics::Direct3D12::*;
use windows::core::s;

use crate::texevents::Hosted;

fn use_gpu_for_cpu_count(logical: u32) -> bool {
    (1..=8).contains(&logical)
}

/// Reserve compute detiling for small hosts. A process affinity mask can
/// understate the machine's logical CPU count, so query all groups once.
pub(crate) fn enabled() -> bool {
    static ENABLED: OnceLock<bool> = OnceLock::new();
    *ENABLED.get_or_init(|| {
        use windows_sys::Win32::System::Threading::{ALL_PROCESSOR_GROUPS, GetActiveProcessorCount};
        // SAFETY: the documented all-groups selector takes no pointers.
        let logical = unsafe { GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) };
        let enabled = use_gpu_for_cpu_count(logical);
        tracing::info!(logical, enabled, "BC texture GPU detiling");
        enabled
    })
}

/// Minimum detiled linear footprint (`64 KiB`) before offloading to GPU compute.
/// Smaller mips and tiny mip tails remain faster on the CPU without dispatch overhead.
pub(crate) const MIN_GPU_DETILE_BYTES: u64 = 64 << 10;

/// Size of each device-local UAV scratch arena (`16 MiB`, covering up to a
/// single `4096×4096 BC7` mip 0 = `16 MiB` exact).
pub(crate) const SCRATCH_SIZE: u64 = 16 << 20;

/// D3D12 `CopyTextureRegion` placed-footprint alignment (`512` bytes).
pub(crate) const PLACEMENT_ALIGN: u64 = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT as u64;

/// Idle duration after which completed scratch arenas are released back to VRAM.
const IDLE_TRIM_AGE: Duration = Duration::from_secs(10);

/// Written for both Microsoft `d3dcompiler_47` and Wine/Proton `vkd3d-shader`:
/// uses `StructuredBuffer<uint>` / `RWStructuredBuffer<uint>` (avoiding
/// `ByteAddressBuffer` methods unsupported by builtin vkd3d-shader) and an
/// explicit D3D12 root signature.
///
/// Regular mips (`blocks_x != 0`, >99% of bytes) dispatch 1D over linear tiled
/// source elements so every 32-thread warp issues 100% contiguous coalesced
/// PCIe reads from the upload heap and scatters into GDDR6 L2-cached VRAM.
/// Mip tails (`blocks_x == 0`, <=32 KiB) dispatch 1D over linear `(x, y)`.
const HLSL_SOURCE: &str = r#"
cbuffer Params : register(b0) {
    uint width;
    uint height;
    uint src_base;
    uint dst_row_pitch;
    uint blocks_x;
    uint block_log2;
    uint bw_l2;
    uint bh_l2;
    uint tail_x;
    uint tail_y;
    uint elem_bytes;
    uint display_mode;
    uint total_elems;
};

StructuredBuffer<uint> src : register(t0);
RWStructuredBuffer<uint> dst : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    uint idx = id.x;
    if (idx >= total_elems) {
        return;
    }

    if (blocks_x != 0u) {
        uint elem_l2 = (elem_bytes == 8u) ? 3u : 4u;
        uint byte_off = idx << elem_l2;
        uint block_idx = byte_off >> block_log2;
        uint b = byte_off & ((1u << block_log2) - 1u);

        uint y_hi = ((b >> 8u) & 1u) | ((b >> 9u) & 2u) | ((b >> 10u) & 4u) | ((b >> 11u) & 8u);
        uint x_hi = ((b >> 9u) & 1u) | ((b >> 10u) & 2u) | ((b >> 11u) & 4u) | ((b >> 12u) & 8u);
        uint bx;
        uint by;
        if (elem_bytes == 8u) {
            if (display_mode != 0u) {
                bx = ((b >> 3u) & 1u) | ((b >> 4u) & 6u) | (x_hi << 3u);
                by = ((b >> 4u) & 1u) | ((b >> 6u) & 2u) | (y_hi << 2u);
            } else {
                bx = ((b >> 3u) & 1u) | ((b >> 5u) & 6u) | (x_hi << 3u);
                by = ((b >> 4u) & 3u) | (y_hi << 2u);
            }
        } else {
            if (display_mode != 0u) {
                bx = ((b >> 4u) & 1u) | ((b >> 5u) & 2u) | (x_hi << 2u);
                by = ((b >> 5u) & 1u) | ((b >> 6u) & 2u) | (y_hi << 2u);
            } else {
                bx = ((b >> 6u) & 3u) | (x_hi << 2u);
                by = ((b >> 4u) & 3u) | (y_hi << 2u);
            }
        }

        uint block_y = block_idx / blocks_x;
        uint block_x = block_idx - block_y * blocks_x;
        uint x = (block_x << bw_l2) + bx;
        uint y = (block_y << bh_l2) + by;
        if (x >= width || y >= height) {
            return;
        }

        uint src_word = (src_base + byte_off) >> 2u;
        uint dst_word = (y * dst_row_pitch + x * elem_bytes) >> 2u;
        dst[dst_word] = src[src_word];
        dst[dst_word + 1u] = src[src_word + 1u];
        if (elem_bytes == 16u) {
            dst[dst_word + 2u] = src[src_word + 2u];
            dst[dst_word + 3u] = src[src_word + 3u];
        }
        return;
    }

    uint y = idx / width;
    uint x = idx - y * width;
    uint tx = x + tail_x;
    uint ty = y + tail_y;
    uint bw_mask = (1u << bw_l2) - 1u;
    uint bh_mask = (1u << bh_l2) - 1u;
    uint bx = tx & bw_mask;
    uint by = ty & bh_mask;

    uint in_block;
    if (elem_bytes == 8u) {
        uint micro = (display_mode != 0u)
            ? (((bx & 1u) << 3u) | ((by & 1u) << 4u) | ((bx & 6u) << 4u) | ((by & 2u) << 6u))
            : (((bx & 1u) << 3u) | ((by & 3u) << 4u) | ((bx & 6u) << 5u));
        uint xh = bx >> 3u;
        uint yh = by >> 2u;
        in_block = micro
            | ((yh & 1u) << 8u)  | ((xh & 1u) << 9u)
            | ((yh & 2u) << 9u)  | ((xh & 2u) << 10u)
            | ((yh & 4u) << 10u) | ((xh & 4u) << 11u)
            | ((yh & 8u) << 11u) | ((xh & 8u) << 12u);
    } else {
        uint micro = (display_mode != 0u)
            ? (((bx & 1u) << 4u) | ((by & 1u) << 5u) | ((bx & 2u) << 5u) | ((by & 2u) << 6u))
            : (((by & 3u) << 4u) | ((bx & 3u) << 6u));
        uint xh = bx >> 2u;
        uint yh = by >> 2u;
        in_block = micro
            | ((yh & 1u) << 8u)  | ((xh & 1u) << 9u)
            | ((yh & 2u) << 9u)  | ((xh & 2u) << 10u)
            | ((yh & 4u) << 10u) | ((xh & 4u) << 11u)
            | ((yh & 8u) << 11u) | ((xh & 8u) << 12u);
    }

    uint src_word = (src_base + in_block) >> 2u;
    uint dst_word = (y * dst_row_pitch + x * elem_bytes) >> 2u;
    dst[dst_word] = src[src_word];
    dst[dst_word + 1u] = src[src_word + 1u];
    if (elem_bytes == 16u) {
        dst[dst_word + 2u] = src[src_word + 2u];
        dst[dst_word + 3u] = src[src_word + 3u];
    }
}
"#;

/// Root constants matching `cbuffer Params : register(b0)` (`13` 32-bit words).
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct DetileParams {
    pub(crate) width: u32,
    pub(crate) height: u32,
    pub(crate) src_base: u32,
    pub(crate) dst_row_pitch: u32,
    pub(crate) blocks_x: u32,
    pub(crate) block_log2: u32,
    pub(crate) bw_l2: u32,
    pub(crate) bh_l2: u32,
    pub(crate) tail_x: u32,
    pub(crate) tail_y: u32,
    pub(crate) elem_bytes: u32,
    pub(crate) display_mode: u32,
    pub(crate) total_elems: u32,
}

const PARAM_WORDS: u32 = 13;

impl DetileParams {
    fn as_words(&self) -> [u32; PARAM_WORDS as usize] {
        [
            self.width,
            self.height,
            self.src_base,
            self.dst_row_pitch,
            self.blocks_x,
            self.block_log2,
            self.bw_l2,
            self.bh_l2,
            self.tail_x,
            self.tail_y,
            self.elem_bytes,
            self.display_mode,
            self.total_elems,
        ]
    }
}

/// One subresource detile dispatch + destination `CopyTextureRegion` footprint.
#[derive(Clone)]
pub(crate) struct GpuDetileDispatch {
    pub(crate) subresource: u32,
    /// Offset is relative to this op's base in the 16 MiB scratch arena (512-byte aligned).
    pub(crate) footprint: D3D12_PLACED_SUBRESOURCE_FOOTPRINT,
    pub(crate) params: DetileParams,
}

/// A queued GPU compute detile operation in `crate::mips::Op`.
pub(crate) struct GpuDetileOp {
    pub(crate) into: Arc<Hosted>,
    /// Upload-heap buffer containing the raw tiled source bytes (`GENERIC_READ`).
    pub(crate) tiled: ID3D12Resource,
    /// 512-byte aligned byte offset of the staged tiled bytes inside `tiled`.
    pub(crate) tiled_offset: u64,
    /// Total linear scratch bytes required across all `dispatches` (`<= SCRATCH_SIZE`).
    pub(crate) scratch_bytes: u64,
    pub(crate) dispatches: Vec<GpuDetileDispatch>,
}

// SAFETY: D3D12 resources are free-threaded.
unsafe impl Send for GpuDetileOp {}

impl Drop for GpuDetileOp {
    fn drop(&mut self) {
        PENDING_OPS.fetch_sub(1, Ordering::Release);
    }
}

/// RAII guard for [`PENDING_OPS`] while staging a [`GpuDetileOp`] so `trim()`
/// cannot evict the last scratch arena between `ensure_ready()` and queuing.
struct PendingGuard(bool);

impl PendingGuard {
    fn acquire() -> Self {
        PENDING_OPS.fetch_add(1, Ordering::AcqRel);
        Self(true)
    }

    fn disarm(mut self) {
        self.0 = false;
    }
}

impl Drop for PendingGuard {
    fn drop(&mut self) {
        if self.0 {
            PENDING_OPS.fetch_sub(1, Ordering::AcqRel);
        }
    }
}

/// Active queued `GpuDetileOp` instances so `trim()` never evicts the last
/// scratch arena while an op is waiting to drain.
static PENDING_OPS: AtomicUsize = AtomicUsize::new(0);

/// Telemetry counters (`ops`, `bytes`) for diagnostics and inspection.
static GPU_DETILE_OPS: AtomicU64 = AtomicU64::new(0);
static GPU_DETILE_BYTES: AtomicU64 = AtomicU64::new(0);

struct Pipeline {
    root: ID3D12RootSignature,
    pso: ID3D12PipelineState,
}

// SAFETY: D3D12 root signatures and pipeline state objects are immutable and free-threaded.
unsafe impl Send for Pipeline {}
unsafe impl Sync for Pipeline {}

static PIPELINE: OnceLock<Option<Pipeline>> = OnceLock::new();

fn build_pipeline(device: &ID3D12Device) -> windows::core::Result<Pipeline> {
    let bytes = crate::host::compile(HLSL_SOURCE, s!("main"), s!("cs_5_1"))?;
    let root = crate::host::root_signature_from_params(
        device,
        &[
            crate::host::root_param_constants(0, PARAM_WORDS),
            crate::host::root_param_descriptor(D3D12_ROOT_PARAMETER_TYPE_SRV, 0),
            crate::host::root_param_descriptor(D3D12_ROOT_PARAMETER_TYPE_UAV, 0),
        ],
    )?;
    // SAFETY: valid compiled CS bytecode and live root signature on `device`.
    let pso = unsafe {
        device.CreateComputePipelineState(&D3D12_COMPUTE_PIPELINE_STATE_DESC {
            pRootSignature: std::mem::transmute_copy(&root),
            CS: D3D12_SHADER_BYTECODE {
                pShaderBytecode: bytes.as_ptr().cast(),
                BytecodeLength: bytes.len(),
            },
            ..Default::default()
        })?
    };
    Ok(Pipeline { root, pso })
}

fn pipeline() -> Option<&'static Pipeline> {
    PIPELINE
        .get_or_init(|| {
            let host = crate::host::host()?;
            match build_pipeline(&host.device) {
                Ok(p) => {
                    tracing::info!("gpu detile: compute pipeline ready (BC1-BC7 2D non-XOR, >= 64 KiB)");
                    Some(p)
                }
                Err(e) => {
                    tracing::warn!(error = %e, "gpu detile: compute pipeline failed to compile; falling back to CPU detile");
                    None
                }
            }
        })
        .as_ref()
}

/// VRAM-aware maximum number of 16 MiB scratch arenas (`4 / 3 / 2 / 1`):
/// - `>= 16 GiB`: 4 arenas (64 MiB peak)
/// - `>= 10 GiB`: 3 arenas (48 MiB peak)
/// - `>= 7 GiB` (8 GB cards): 2 arenas (32 MiB peak)
/// - `< 7 GiB` (6 GB cards / unknown): 1 arena (16 MiB peak)
pub(crate) fn max_arenas_for_vram(dedicated_vram: u64) -> usize {
    const GIB: u64 = 1 << 30;
    if dedicated_vram >= 16 * GIB {
        4
    } else if dedicated_vram >= 10 * GIB {
        3
    } else if dedicated_vram >= 7 * GIB {
        2
    } else {
        1
    }
}

struct Arena {
    buffer: ID3D12Resource,
    /// Highest submission number that recorded commands using this arena.
    sent_in: u64,
    /// Last wall-clock instant this arena was acquired.
    last_used: Instant,
}

// SAFETY: `ID3D12Resource` is free-threaded.
unsafe impl Send for Arena {}

static POOL: Mutex<Vec<Arena>> = Mutex::new(Vec::new());
/// Lock-free mirror of `POOL.len()` so `trim()` skips locking when empty.
static POOL_LEN: AtomicUsize = AtomicUsize::new(0);

/// Pure selection helper for unit tests: picks an idle arena, requests
/// allocation if below `cap`, or falls back to the oldest in-flight arena
/// (round-robin, zero livelock because all `mips_send` lists serialize in FIFO
/// order on `GRAPHICS` with explicit `COMMON <-> UAV <-> COPY_SOURCE` barriers).
#[derive(Debug, PartialEq, Eq)]
enum AcquirePlan {
    Reuse(usize),
    Allocate,
}

fn plan_acquire(sent_ins: &[u64], finished: u64, cap: usize, over_budget: bool) -> AcquirePlan {
    if let Some((idx, _)) = sent_ins.iter().enumerate().find(|&(_, &s)| s <= finished) {
        return AcquirePlan::Reuse(idx);
    }
    if sent_ins.is_empty() || (!over_budget && sent_ins.len() < cap.max(1)) {
        return AcquirePlan::Allocate;
    }
    let oldest = sent_ins
        .iter()
        .enumerate()
        .min_by_key(|&(_, &s)| s)
        .map_or(0, |(idx, _)| idx);
    AcquirePlan::Reuse(oldest)
}

/// Pure eviction helper for unit tests: returns indices of completed arenas
/// (`sent_in <= finished`) to drop, keeping `0` when `over_budget && pending == 0`,
/// else dropping arenas idle for at least `idle_age` while preserving at least
/// 1 arena whenever `pending > 0`.
fn plan_trim(
    arenas: &[(u64, Duration)],
    finished: u64,
    over_budget: bool,
    pending: usize,
    idle_age: Duration,
) -> Vec<usize> {
    let keep_min = usize::from(pending > 0);
    let mut remaining = arenas.len();
    let mut evict = Vec::new();
    for (idx, &(sent_in, age)) in arenas.iter().enumerate() {
        if sent_in > finished {
            continue;
        }
        let drop_it = if over_budget { true } else { age >= idle_age };
        if drop_it && remaining > keep_min {
            evict.push(idx);
            remaining -= 1;
        }
    }
    evict
}

/// Ensures the compute pipeline and at least one 16 MiB scratch arena exist
/// before a worker thread stages an `Op::GpuDetile`. Caller must hold a
/// [`PendingGuard`] (`PENDING_OPS > 0`) before calling so `trim()` (which reads
/// `PENDING_OPS` under `POOL`) cannot evict the observed arena. Returns `false`
/// when DXGI reports over-budget or VRAM allocation fails so callers
/// transparently fall back to CPU detiling.
fn ensure_ready() -> bool {
    if crate::cardmem::figures().is_some_and(|f| f.over_budget()) {
        return false;
    }
    if pipeline().is_none() {
        return false;
    }
    {
        let mut pool = POOL
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if let Some(first) = pool.first_mut() {
            first.last_used = Instant::now();
            return true;
        }
    }
    let Some(host) = crate::host::host() else {
        return false;
    };
    let Some(buffer) = host.uav_buffer(crate::hostmem::Pool::Bind, SCRATCH_SIZE) else {
        return false;
    };
    crate::host::name(&buffer, || "gpu detile scratch (16 MiB)".into());
    let mut spare = None;
    {
        let mut pool = POOL
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        let cap = max_arenas_for_vram(host.adapter_memory());
        if pool.len() < cap {
            pool.push(Arena {
                buffer,
                sent_in: 0,
                last_used: Instant::now(),
            });
            POOL_LEN.store(pool.len(), Ordering::Release);
        } else {
            if let Some(first) = pool.first_mut() {
                first.last_used = Instant::now();
            }
            spare = Some(buffer);
        }
    }
    drop(spare);
    true
}

/// Whether the GPU detile compute pipeline is compiled and ready.
pub(crate) fn pipeline_ready() -> bool {
    pipeline().is_some()
}

/// Acquires a 16 MiB scratch arena for `Host::mips_send(number)`.
pub(crate) fn acquire_scratch(number: u64) -> Option<ID3D12Resource> {
    let host = crate::host::host()?;
    let cap = max_arenas_for_vram(host.adapter_memory());
    let finished = crate::host::finished();
    let over_budget = crate::cardmem::figures().is_some_and(|f| f.over_budget());
    let now = Instant::now();
    let need_alloc = {
        let mut pool = POOL
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        let sent_ins: Vec<u64> = pool.iter().map(|a| a.sent_in).collect();
        match plan_acquire(&sent_ins, finished, cap, over_budget) {
            AcquirePlan::Reuse(idx) => {
                let a = &mut pool[idx];
                a.sent_in = a.sent_in.max(number);
                a.last_used = now;
                return Some(a.buffer.clone());
            }
            AcquirePlan::Allocate => true,
        }
    };
    if need_alloc && let Some(buffer) = host.uav_buffer(crate::hostmem::Pool::Bind, SCRATCH_SIZE) {
        crate::host::name(&buffer, || "gpu detile scratch (16 MiB)".into());
        let mut spare = None;
        let chosen = {
            let mut pool = POOL
                .lock()
                .unwrap_or_else(std::sync::PoisonError::into_inner);
            if pool.is_empty() || (!over_budget && pool.len() < cap) {
                let out = buffer.clone();
                pool.push(Arena {
                    buffer,
                    sent_in: number,
                    last_used: now,
                });
                POOL_LEN.store(pool.len(), Ordering::Release);
                Some(out)
            } else {
                spare = Some(buffer);
                let idx = pool
                    .iter()
                    .enumerate()
                    .min_by_key(|&(_, a)| a.sent_in)
                    .map(|(i, _)| i)?;
                let a = &mut pool[idx];
                a.sent_in = a.sent_in.max(number);
                a.last_used = now;
                Some(a.buffer.clone())
            }
        };
        drop(spare);
        return chosen;
    }
    // Allocation failed (e.g. VRAM pressure): fall back to oldest existing arena.
    let mut pool = POOL
        .lock()
        .unwrap_or_else(std::sync::PoisonError::into_inner);
    let idx = pool
        .iter()
        .enumerate()
        .min_by_key(|&(_, a)| a.sent_in)
        .map(|(i, _)| i)?;
    let a = &mut pool[idx];
    a.sent_in = a.sent_in.max(number);
    a.last_used = now;
    Some(a.buffer.clone())
}

/// Trims completed idle scratch arenas once per submission (`crate::mips::submission`).
/// Drops evicted `ID3D12Resource` handles strictly outside the pool mutex.
pub(crate) fn trim(finished: u64, over_budget: bool) {
    if POOL_LEN.load(Ordering::Acquire) == 0 {
        return;
    }
    let now = Instant::now();
    let evicted: Vec<ID3D12Resource> = {
        let mut pool = POOL
            .lock()
            .unwrap_or_else(std::sync::PoisonError::into_inner);
        if pool.is_empty() {
            return;
        }
        // Read `PENDING_OPS` inside `POOL` to serialize against `try_stage`'s
        // `PendingGuard::acquire()` -> `ensure_ready()` lock release.
        let pending = PENDING_OPS.load(Ordering::Acquire);
        let snapshot: Vec<(u64, Duration)> = pool
            .iter()
            .map(|a| (a.sent_in, now.saturating_duration_since(a.last_used)))
            .collect();
        let indices = plan_trim(&snapshot, finished, over_budget, pending, IDLE_TRIM_AGE);
        if indices.is_empty() {
            return;
        }
        let mut out = Vec::with_capacity(indices.len());
        for idx in indices.into_iter().rev() {
            out.push(pool.swap_remove(idx).buffer);
        }
        POOL_LEN.store(pool.len(), Ordering::Release);
        out
    };
    drop(evicted);
}

/// Whether `layout` is a 2D non-XOR single-sampled BC1–BC7 tiled layout
/// supported by our compute shader.
pub(crate) fn eligible_layout(layout: &Layout) -> bool {
    layout.desc.dimension == Dimension::Tex2d
        && layout.desc.samples == 1
        && !layout.thick
        && layout.desc.block == 4
        && matches!(layout.desc.element_bytes, 8 | 16)
        && matches!(
            layout.desc.swizzle,
            Swizzle::SW_256B_S
                | Swizzle::SW_256B_D
                | Swizzle::SW_4KB_S
                | Swizzle::SW_4KB_D
                | Swizzle::SW_64KB_S
                | Swizzle::SW_64KB_D
        )
}

/// Computes `(part_start, part_extent)` in `layout` for `(mip, slice)`.
fn tiled_part_range(layout: &Layout, mip: u32, slice: u32) -> Option<(u64, u64)> {
    let m = layout.mips.get(mip as usize)?;
    if slice >= layout.slices {
        return None;
    }
    let start = u64::from(slice)
        .checked_mul(layout.slice_size)?
        .checked_add(m.offset)?;
    let extent = match m.tail {
        Some(_) => layout.alignment,
        None => u64::from(m.pitch)
            .checked_mul(u64::from(m.rows))?
            .checked_mul(u64::from(layout.desc.element_bytes))?,
    };
    Some((start, extent))
}

/// Builds the 12-word `DetileParams` for one subresource.
pub(crate) fn build_params(
    layout: &Layout,
    mip: u32,
    src_base: u32,
    dst_row_pitch: u32,
) -> Option<DetileParams> {
    if !eligible_layout(layout) {
        return None;
    }
    let m = layout.mips.get(mip as usize)?;
    if m.width == 0 || m.height == 0 || dst_row_pitch == 0 || !dst_row_pitch.is_multiple_of(4) {
        return None;
    }
    let block_log2 = layout.alignment.trailing_zeros();
    let bw_l2 = layout.block[0].trailing_zeros();
    let bh_l2 = layout.block[1].trailing_zeros();
    let elem_l2 = layout.desc.element_bytes.trailing_zeros();
    let (tail_x, tail_y) = m.tail.map_or((0, 0), |t| (t.x, t.y));
    let (blocks_x, total_elems) = if m.tail.is_some() {
        (0u32, m.width.checked_mul(m.height)?)
    } else {
        let bx = m.pitch >> bw_l2;
        let by = m.rows >> bh_l2;
        let elems_per_block = 1u32 << (block_log2 - elem_l2);
        let total = bx.checked_mul(by)?.checked_mul(elems_per_block)?;
        if total.div_ceil(64) > 65_535 {
            return None;
        }
        (bx, total)
    };
    let display_mode = u32::from(matches!(
        layout.desc.swizzle,
        Swizzle::SW_256B_D | Swizzle::SW_4KB_D | Swizzle::SW_64KB_D
    ));
    Some(DetileParams {
        width: m.width,
        height: m.height,
        src_base,
        dst_row_pitch,
        blocks_x,
        block_log2,
        bw_l2,
        bh_l2,
        tail_x,
        tail_y,
        elem_bytes: layout.desc.element_bytes,
        display_mode,
        total_elems,
    })
}

/// One subresource request passed from `crate::mips::detile` into [`try_stage`].
pub(crate) struct StagePart {
    pub(crate) subresource: u32,
    pub(crate) footprint: D3D12_PLACED_SUBRESOURCE_FOOTPRINT,
    pub(crate) tiled_start: u64,
    pub(crate) tiled_extent: u64,
    pub(crate) params: DetileParams,
}

/// Attempts to stage a GPU compute detile op for all `parts` of a `mips::detile`
/// read. Copies the raw tiled byte span `[min_start..max_end)` into upload memory
/// with a single contiguous `memcpy` (zero CPU swizzle math). Returns `None` if
/// ineligible or if scratch/upload allocation fails so the caller falls back
/// cleanly to CPU detiling.
pub(crate) fn try_stage(
    hosted: &Arc<Hosted>,
    layout: &Layout,
    bytes: &[u8],
    total_linear_bytes: u64,
    parts: &[StagePart],
) -> Option<GpuDetileOp> {
    if parts.is_empty()
        || !(MIN_GPU_DETILE_BYTES..=SCRATCH_SIZE).contains(&total_linear_bytes)
        || !eligible_layout(layout)
    {
        return None;
    }
    let mut min_start = u64::MAX;
    let mut max_end = 0u64;
    let bytes_len = bytes.len() as u64;
    for p in parts {
        let end = p.tiled_start.checked_add(p.tiled_extent)?;
        if end > bytes_len || p.tiled_extent == 0 {
            return None;
        }
        min_start = min_start.min(p.tiled_start);
        max_end = max_end.max(end);
    }
    let src_min = min_start & !3u64;
    let src_span = max_end.checked_sub(src_min)?;
    if src_span == 0 || src_span > u32::MAX as u64 {
        return None;
    }
    // Acquire `PENDING_OPS` *before* `ensure_ready()` so `trim()` (which checks
    // `PENDING_OPS` under `POOL`) can never evict the last arena in the window
    // between `ensure_ready()` and queuing `GpuDetileOp`.
    let pending = PendingGuard::acquire();
    if !ensure_ready() {
        return None;
    }
    let upload_len = src_span.next_multiple_of(16);
    let (tiled, tiled_offset, dst_ptr) = crate::texevents::upload_memory(upload_len)?;
    // SAFETY: `src_min..max_end` is validated within `bytes`, and `dst_ptr`
    // points to `upload_len >= src_span` writable mapped upload bytes.
    unsafe {
        std::ptr::copy_nonoverlapping(
            bytes.as_ptr().add(src_min as usize),
            dst_ptr,
            src_span as usize,
        );
    }
    let mut dispatches = Vec::with_capacity(parts.len());
    for p in parts {
        let rel = u32::try_from(p.tiled_start.checked_sub(src_min)?).ok()?;
        if !rel.is_multiple_of(4) {
            return None;
        }
        let mut params = p.params;
        params.src_base = rel;
        dispatches.push(GpuDetileDispatch {
            subresource: p.subresource,
            footprint: p.footprint,
            params,
        });
    }
    pending.disarm();
    GPU_DETILE_BYTES.fetch_add(total_linear_bytes, Ordering::Relaxed);
    if GPU_DETILE_OPS.fetch_add(1, Ordering::Relaxed) == 0 {
        tracing::info!(
            "GPU detile: first staged operation, {} bytes, {} parts",
            total_linear_bytes,
            dispatches.len()
        );
    }
    Some(GpuDetileOp {
        into: hosted.clone(),
        tiled,
        tiled_offset,
        scratch_bytes: total_linear_bytes,
        dispatches,
    })
}

/// Computes `(tiled_start, tiled_extent, params)` for one part against a
/// (possibly relocated) layout `r` and slice `in_layout`.
pub(crate) fn stage_part(
    r: &Layout,
    mip: u32,
    in_layout: u32,
    subresource: u32,
    footprint: D3D12_PLACED_SUBRESOURCE_FOOTPRINT,
) -> Option<StagePart> {
    let (tiled_start, tiled_extent) = tiled_part_range(r, mip, in_layout)?;
    let params = build_params(r, mip, 0, footprint.Footprint.RowPitch)?;
    Some(StagePart {
        subresource,
        footprint,
        tiled_start,
        tiled_extent,
        params,
    })
}

/// Binds the compute pipeline once per wave on `list`.
///
/// # Safety
/// `list` must be an open `DIRECT` or `COMPUTE` command list on the host device.
pub(crate) unsafe fn bind_pipeline(list: &ID3D12GraphicsCommandList) -> bool {
    let Some(p) = pipeline() else {
        return false;
    };
    unsafe {
        list.SetComputeRootSignature(&p.root);
        list.SetPipelineState(&p.pso);
    }
    true
}

/// Records all compute dispatches for `op` into `scratch` starting at
/// `scratch_base` (512-byte aligned). Caller must have bound the pipeline via
/// [`bind_pipeline`] and transitioned `scratch` to `UNORDERED_ACCESS`.
///
/// # Safety
/// `list` must be open, `scratch` must be in `UNORDERED_ACCESS` with at least
/// `scratch_base + op.scratch_bytes` bytes, and `op.tiled` must remain alive
/// until the submission finishes.
pub(crate) unsafe fn record_dispatches(
    list: &ID3D12GraphicsCommandList,
    scratch: &ID3D12Resource,
    scratch_base: u64,
    op: &GpuDetileOp,
) {
    let src_va = unsafe { op.tiled.GetGPUVirtualAddress() } + op.tiled_offset;
    let scratch_va = unsafe { scratch.GetGPUVirtualAddress() } + scratch_base;
    unsafe {
        list.SetComputeRootShaderResourceView(1, src_va);
    }
    for d in &op.dispatches {
        let words = d.params.as_words();
        let gx = d.params.total_elems.div_ceil(64);
        unsafe {
            list.SetComputeRoot32BitConstants(0, PARAM_WORDS, words.as_ptr().cast(), 0);
            list.SetComputeRootUnorderedAccessView(2, scratch_va + d.footprint.Offset);
            list.Dispatch(gx, 1, 1);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn gpu_detile_requires_a_known_small_host() {
        for n in [0, 9, 12, 16, 24, 64, 128, u32::MAX] {
            assert!(!use_gpu_for_cpu_count(n));
        }
        for n in 1..=8 {
            assert!(use_gpu_for_cpu_count(n));
        }
    }
    use larp_formats::texture::Desc;

    #[test]
    fn max_arenas_scales_with_dedicated_vram() {
        const GIB: u64 = 1 << 30;
        assert_eq!(max_arenas_for_vram(0), 1);
        assert_eq!(max_arenas_for_vram(6 * GIB), 1);
        assert_eq!(max_arenas_for_vram(8 * GIB), 2);
        assert_eq!(max_arenas_for_vram(10 * GIB), 3);
        assert_eq!(max_arenas_for_vram(12 * GIB), 3);
        assert_eq!(max_arenas_for_vram(16 * GIB), 4);
        assert_eq!(max_arenas_for_vram(24 * GIB), 4);
    }

    #[test]
    fn acquire_and_trim_avoid_livelock_and_honor_over_budget() {
        // Reuses idle arena first.
        assert_eq!(plan_acquire(&[10, 12], 10, 2, false), AcquirePlan::Reuse(0));
        // Allocates when all existing arenas are in flight and below cap.
        assert_eq!(plan_acquire(&[11], 10, 2, false), AcquirePlan::Allocate);
        // Under DXGI over_budget, reuses an existing in-flight arena instead of
        // allocating a second 16 MiB buffer that trim() would immediately evict.
        assert_eq!(plan_acquire(&[11], 10, 2, true), AcquirePlan::Reuse(0));
        // Empty pool still requests Allocate even under over_budget (required to drain).
        assert_eq!(plan_acquire(&[], 10, 2, true), AcquirePlan::Allocate);
        // At cap with all arenas in flight: round-robin reuses oldest (no livelock).
        assert_eq!(plan_acquire(&[15, 12], 10, 2, false), AcquirePlan::Reuse(1));

        let idle = Duration::from_secs(12);
        let fresh = Duration::from_secs(1);
        // Under over_budget with 0 pending ops: keep = 0 (drops all completed arenas).
        assert_eq!(
            plan_trim(&[(5, fresh), (6, fresh)], 10, true, 0, IDLE_TRIM_AGE),
            vec![0, 1]
        );
        // Under over_budget with pending GPU detile ops: preserves at least 1 arena.
        assert_eq!(
            plan_trim(&[(5, fresh), (6, fresh)], 10, true, 1, IDLE_TRIM_AGE),
            vec![0]
        );
        // Normal budget: drops only completed arenas idle >= 10s; never drops in-flight.
        assert_eq!(
            plan_trim(
                &[(5, idle), (12, idle), (6, fresh)],
                10,
                false,
                0,
                IDLE_TRIM_AGE
            ),
            vec![0]
        );
    }

    #[test]
    fn eligible_layout_accepts_only_2d_non_xor_bc1_to_bc7() {
        let base = Desc {
            dimension: Dimension::Tex2d,
            width: 512,
            height: 512,
            depth: 1,
            mips: 4,
            element_bytes: 16,
            block: 4,
            samples: 1,
            swizzle: Swizzle::SW_64KB_S,
        };
        assert!(eligible_layout(&Layout::new(&base).unwrap()));
        for sw in [
            Swizzle::SW_256B_S,
            Swizzle::SW_256B_D,
            Swizzle::SW_4KB_S,
            Swizzle::SW_4KB_D,
            Swizzle::SW_64KB_S,
            Swizzle::SW_64KB_D,
        ] {
            for eb in [8, 16] {
                let d = Desc {
                    swizzle: sw,
                    element_bytes: eb,
                    ..base
                };
                assert!(
                    eligible_layout(&Layout::new(&d).unwrap()),
                    "sw={sw:?} eb={eb}"
                );
            }
        }
        // Reject linear, XOR, 3D, non-BC, MSAA.
        assert!(!eligible_layout(
            &Layout::new(&Desc {
                swizzle: Swizzle::LINEAR,
                ..base
            })
            .unwrap()
        ));
        assert!(!eligible_layout(
            &Layout::new(&Desc {
                swizzle: Swizzle::SW_64KB_S_X,
                ..base
            })
            .unwrap()
        ));
        assert!(!eligible_layout(
            &Layout::new(&Desc {
                dimension: Dimension::Tex3d,
                depth: 8,
                ..base
            })
            .unwrap()
        ));
        assert!(!eligible_layout(
            &Layout::new(&Desc {
                block: 1,
                element_bytes: 4,
                ..base
            })
            .unwrap()
        ));
        assert!(!eligible_layout(
            &Layout::new(&Desc {
                mips: 1,
                samples: 4,
                block: 1,
                element_bytes: 4,
                ..base
            })
            .unwrap()
        ));
    }

    #[test]
    #[ignore = "requires a D3D12 device"]
    fn gpu_matches_cpu_detile_byte_for_byte() {
        use windows::Win32::Graphics::Direct3D::D3D_FEATURE_LEVEL_12_0;
        use windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC;
        use windows::Win32::System::Threading::{CreateEventW, WaitForSingleObject};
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
            let adapter: IDXGIAdapter3 =
                factory.EnumAdapterByLuid(device.GetAdapterLuid()).unwrap();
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
        let pipe = build_pipeline(&device).expect("compile detile compute pipeline");

        let queue: ID3D12CommandQueue = unsafe {
            device.CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC {
                Type: D3D12_COMMAND_LIST_TYPE_DIRECT,
                ..Default::default()
            })
        }
        .expect("CreateCommandQueue");
        let alloc: ID3D12CommandAllocator =
            unsafe { device.CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT) }
                .expect("CreateCommandAllocator");
        let list: ID3D12GraphicsCommandList =
            unsafe { device.CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, &alloc, None) }
                .expect("CreateCommandList");
        unsafe { list.Close() }.unwrap();
        let fence: ID3D12Fence = unsafe { device.CreateFence(0, D3D12_FENCE_FLAG_NONE) }.unwrap();
        let event = unsafe { CreateEventW(None, false, false, None) }.unwrap();

        let make_buf = |heap_type: D3D12_HEAP_TYPE,
                        size: u64,
                        flags: D3D12_RESOURCE_FLAGS,
                        state: D3D12_RESOURCE_STATES|
         -> ID3D12Resource {
            let heap = D3D12_HEAP_PROPERTIES {
                Type: heap_type,
                ..Default::default()
            };
            let desc = D3D12_RESOURCE_DESC {
                Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
                Width: size.max(256),
                Height: 1,
                DepthOrArraySize: 1,
                MipLevels: 1,
                SampleDesc: DXGI_SAMPLE_DESC {
                    Count: 1,
                    Quality: 0,
                },
                Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                Flags: flags,
                ..Default::default()
            };
            let mut res: Option<ID3D12Resource> = None;
            unsafe {
                device
                    .CreateCommittedResource(
                        &heap,
                        D3D12_HEAP_FLAG_NONE,
                        &desc,
                        state,
                        None,
                        &mut res,
                    )
                    .expect("CreateCommittedResource");
            }
            res.unwrap()
        };

        let mut fence_val = 0u64;
        let cases: &[(u32, u32, u32, u32, u32, Swizzle)] = &[
            // All 6 non-XOR swizzles × BC1 (8B) and BC7 (16B), including mip tails + arrays + non-PoT
            (512, 512, 1, 8, 8, Swizzle::SW_64KB_S),
            (512, 512, 1, 8, 16, Swizzle::SW_64KB_S),
            (512, 256, 2, 7, 8, Swizzle::SW_64KB_D),
            (512, 256, 2, 7, 16, Swizzle::SW_64KB_D),
            (256, 256, 1, 7, 8, Swizzle::SW_4KB_S),
            (256, 256, 1, 7, 16, Swizzle::SW_4KB_S),
            (256, 128, 2, 6, 8, Swizzle::SW_4KB_D),
            (256, 128, 2, 6, 16, Swizzle::SW_4KB_D),
            (128, 128, 1, 4, 8, Swizzle::SW_256B_S),
            (128, 128, 1, 4, 16, Swizzle::SW_256B_S),
            (128, 64, 2, 4, 8, Swizzle::SW_256B_D),
            (128, 64, 2, 4, 16, Swizzle::SW_256B_D),
            // Non-power-of-two odd dimensions (BC blocks not aligned to macro-tile or 256B RowPitch)
            (300, 180, 1, 6, 16, Swizzle::SW_64KB_S),
            (300, 180, 1, 6, 8, Swizzle::SW_64KB_D),
            (100, 60, 3, 5, 16, Swizzle::SW_4KB_S),
            (17, 13, 1, 3, 8, Swizzle::SW_64KB_S),
        ];

        for (case_idx, &(w, h, depth, mips, elem_bytes, swizzle)) in cases.iter().enumerate() {
            let desc = Desc {
                dimension: Dimension::Tex2d,
                width: w,
                height: h,
                depth,
                mips,
                element_bytes: elem_bytes,
                block: 4,
                samples: 1,
                swizzle,
            };
            let layout = Layout::new(&desc).expect("valid layout");
            assert!(eligible_layout(&layout));

            // Deterministic pseudo-random tiled payload.
            let mut tiled = vec![0u8; layout.size as usize];
            let mut state = 0x9E37_79B9_7F4A_7C15u64
                ^ (case_idx as u64 + 1).wrapping_mul(0xBF58_476D_1CE4_E5B9);
            for chunk in tiled.chunks_exact_mut(8) {
                state = state.wrapping_add(0x9E37_79B9_7F4A_7C15);
                let mut z = state;
                z = (z ^ (z >> 30)).wrapping_mul(0xBF58_476D_1CE4_E5B9);
                z = (z ^ (z >> 27)).wrapping_mul(0x94D0_49BB_1331_11EB);
                z ^= z >> 31;
                chunk.copy_from_slice(&z.to_le_bytes());
            }

            let upload = make_buf(
                D3D12_HEAP_TYPE_UPLOAD,
                tiled.len() as u64,
                D3D12_RESOURCE_FLAG_NONE,
                D3D12_RESOURCE_STATE_GENERIC_READ,
            );
            unsafe {
                let mut ptr = std::ptr::null_mut();
                upload.Map(0, None, Some(&mut ptr)).unwrap();
                std::ptr::copy_nonoverlapping(tiled.as_ptr(), ptr.cast::<u8>(), tiled.len());
                upload.Unmap(0, None);
            }

            // Test every mip (regular + tail) across every array slice.
            for slice in 0..layout.slices {
                for mip in 0..layout.desc.mips {
                    let m = &layout.mips[mip as usize];
                    let row_bytes = (m.width * elem_bytes) as usize;
                    let row_pitch = (row_bytes as u32).next_multiple_of(256);
                    let linear_bytes = u64::from(row_pitch) * u64::from(m.height);
                    let mut cpu_out = vec![0xAAu8; linear_bytes as usize];
                    layout
                        .detile(
                            &tiled,
                            mip,
                            slice,
                            &mut cpu_out,
                            row_pitch as usize,
                            linear_bytes as usize,
                        )
                        .expect("CPU detile");

                    let (part_start, _) = tiled_part_range(&layout, mip, slice).unwrap();
                    let params = build_params(&layout, mip, part_start as u32, row_pitch).unwrap();

                    let scratch_base = (fence_val % 4) * PLACEMENT_ALIGN;
                    let uav = make_buf(
                        D3D12_HEAP_TYPE_DEFAULT,
                        scratch_base + linear_bytes,
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_COMMON,
                    );
                    let readback = make_buf(
                        D3D12_HEAP_TYPE_READBACK,
                        linear_bytes,
                        D3D12_RESOURCE_FLAG_NONE,
                        D3D12_RESOURCE_STATE_COPY_DEST,
                    );

                    let barrier = |res: &ID3D12Resource,
                                   before: D3D12_RESOURCE_STATES,
                                   after: D3D12_RESOURCE_STATES| {
                        D3D12_RESOURCE_BARRIER {
                            Type: D3D12_RESOURCE_BARRIER_TYPE_TRANSITION,
                            Flags: D3D12_RESOURCE_BARRIER_FLAG_NONE,
                            Anonymous: D3D12_RESOURCE_BARRIER_0 {
                                Transition: std::mem::ManuallyDrop::new(
                                    D3D12_RESOURCE_TRANSITION_BARRIER {
                                        pResource: unsafe { std::mem::transmute_copy(res) },
                                        Subresource: D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        StateBefore: before,
                                        StateAfter: after,
                                    },
                                ),
                            },
                        }
                    };

                    unsafe {
                        alloc.Reset().unwrap();
                        list.Reset(&alloc, None).unwrap();
                        list.ResourceBarrier(&[barrier(
                            &uav,
                            D3D12_RESOURCE_STATE_COMMON,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        )]);
                        list.SetComputeRootSignature(&pipe.root);
                        list.SetPipelineState(&pipe.pso);
                        let words = params.as_words();
                        list.SetComputeRoot32BitConstants(0, PARAM_WORDS, words.as_ptr().cast(), 0);
                        list.SetComputeRootShaderResourceView(1, upload.GetGPUVirtualAddress());
                        list.SetComputeRootUnorderedAccessView(
                            2,
                            uav.GetGPUVirtualAddress() + scratch_base,
                        );
                        list.Dispatch(params.total_elems.div_ceil(64), 1, 1);
                        list.ResourceBarrier(&[barrier(
                            &uav,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_COPY_SOURCE,
                        )]);
                        list.CopyBufferRegion(&readback, 0, &uav, scratch_base, linear_bytes);
                        list.ResourceBarrier(&[barrier(
                            &uav,
                            D3D12_RESOURCE_STATE_COPY_SOURCE,
                            D3D12_RESOURCE_STATE_COMMON,
                        )]);
                        list.Close().unwrap();

                        let cmd: ID3D12CommandList = list.cast().unwrap();
                        queue.ExecuteCommandLists(&[Some(cmd)]);
                        fence_val += 1;
                        queue.Signal(&fence, fence_val).unwrap();
                        if fence.GetCompletedValue() < fence_val {
                            fence.SetEventOnCompletion(fence_val, event).unwrap();
                            assert_eq!(
                                WaitForSingleObject(event, 30_000),
                                windows::Win32::Foundation::WAIT_OBJECT_0
                            );
                        }

                        let mut ptr = std::ptr::null_mut();
                        let range = D3D12_RANGE {
                            Begin: 0,
                            End: linear_bytes as usize,
                        };
                        readback.Map(0, Some(&range), Some(&mut ptr)).unwrap();
                        let gpu_out =
                            std::slice::from_raw_parts(ptr.cast::<u8>(), linear_bytes as usize);
                        for y in 0..m.height as usize {
                            let off = y * row_pitch as usize;
                            assert_eq!(
                                &gpu_out[off..off + row_bytes],
                                &cpu_out[off..off + row_bytes],
                                "mismatch case={case_idx} sw={swizzle:?} eb={elem_bytes} {w}x{h} slice={slice} mip={mip} tail={:?} row={y}",
                                m.tail
                            );
                        }
                        let empty = D3D12_RANGE { Begin: 0, End: 0 };
                        readback.Unmap(0, Some(&empty));
                    }
                }
            }
        }
        unsafe {
            windows::Win32::Foundation::CloseHandle(event).unwrap();
        }
        eprintln!("detile cases={} dispatches={fence_val}", cases.len());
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
