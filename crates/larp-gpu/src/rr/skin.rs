//! Where the title's skin lighting changed the picture, for Ray
//! Reconstruction (`DLSSD.ScreenSpaceSubsurfaceScatteringGuide`). NVIDIA asks
//! for the brightness of the colour after the screen-space subsurface
//! scattering less its brightness before, `(r + 2g + b) / 4`, 0 where there
//! is no such material, in one half-float channel at the render size
//! (Streamline's DLSS-RR programming guide, 4.1.12). As beer 0.13.0 makes
//! it.
//!
//! The title adds the skin's diffuse light, blurred under the skin and
//! times its albedo, to the scene's colour with a run of tile draws (pixel
//! programs [`RESOLVES`]: one code under two bindings, which writes the
//! first target alone). The guide is that run's change of the colour:
//! - before the run's first draw, the colour's brightness is stored
//!   ([`before`]);
//! - where the run ends, the stored brightness is taken from the colour's
//!   then, in place ([`after`]): before the next other draw into the
//!   colour, a resolve draw into another, a barrier of the title's that
//!   names the colour, or where the list closes. No barrier of the title's
//!   named the colour since the run began, so it is still in the target
//!   layout its draws had it in, which the passes take it out of and back
//!   to (`crate::barriers::target_read`);
//! - the upscaling takes the guide of its frame, else the newest fresh one
//!   of its size ([`take`]).
//!
//! The passes run in the title's list between its draws
//! (`crate::draw::State::skin_guide`), which sets its own state again after
//! them. A frame without such draws (no skin in view) has no guide, and null
//! is bound. Only while Ray Reconstruction is watched (`super::watching`).

use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering::Relaxed};
use std::sync::{Arc, Mutex, MutexGuard, OnceLock};

use windows::Win32::Graphics::Direct3D12::*;
use windows::Win32::Graphics::Dxgi::Common::*;

use crate::host::{HostList, transition};
use crate::resource::HostTexture;

/// The pixel programs of the title's skin light resolve.
const RESOLVES: [&str; 2] = ["e070816c3b889df0", "3fda18401a281695"];

/// Whether a pipeline of these stages draws the skin light resolve: asked
/// once, where the pipeline is made.
pub(crate) fn resolves(stages: &[crate::pipeline::host::Stage]) -> bool {
    stages.iter().any(|stage| resolve(&stage.shader.hash))
}

fn resolve(hash: &str) -> bool {
    RESOLVES.contains(&hash)
}

const FORMAT: DXGI_FORMAT = DXGI_FORMAT_R16_FLOAT;
/// The guides a run takes in turn: one is written while the upscalings of
/// the frames before may still read others.
const RING: usize = 4;
/// The guides of the ring at most: it grows past [`RING`] only while every
/// guide is still written or read.
const MOST_GUIDES: usize = 2 * RING;
/// A change of brightness no larger than this is none.
const LEAST: f32 = 1e-6;
/// A guide noted this many render frames before the upscaling's, or more,
/// is not given.
const FRESH: u64 = 2;
/// The heaps of the passes' two views at most (one a run, held by the lists
/// that name it until they have run).
const MOST_HEAPS: usize = 16;
/// The state the guides rest in: read by NGX's evaluation.
const REST: D3D12_RESOURCE_STATES = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
const GROUP: u32 = 8;
/// What the card's time in the passes goes under (`crate::cardzones`).
const CARD_SKIN: &str = "layer: Ray Reconstruction's skin guide";

/// The two passes: 4 constants; t0 the title's colour, u0 the guide.
const SOURCE: &str = r"
cbuffer Constants : register(b0) {
    uint width;
    uint height;
    // 0: the colour's brightness is stored; 1: the stored one is taken from
    // the colour's now.
    uint after;
    float least;
};
Texture2D<float4> colour : register(t0);
RWTexture2D<float> guide : register(u0);

// Tested on its bits: the compiler may fold isfinite away.
bool finite_bits(float x) {
    return (asuint(x) & 0x7f800000u) != 0x7f800000u;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) {
        return;
    }
    float3 c = colour[id.xy].rgb;
    // NVIDIA's luminance for the guide.
    float brightness = (c.r + 2.0 * c.g + c.b) * 0.25;
    brightness = finite_bits(brightness) ? clamp(brightness, -65504.0, 65504.0) : 0.0;
    if (after == 0u) {
        guide[id.xy] = brightness;
        return;
    }
    // As the half float holds it, so that a pixel the skin light left alone
    // gives 0, as NVIDIA asks of pixels without the material; a half
    // float's step of it (a store that rounds otherwise) is none too.
    float stored = guide[id.xy];
    float change = f16tof32(f32tof16(brightness)) - stored;
    float none = max(least, abs(stored) * (1.0 / 1024.0));
    guide[id.xy] = (finite_bits(change) && abs(change) > none) ? change : 0.0;
}
";

fn lock<T>(m: &Mutex<T>) -> MutexGuard<'_, T> {
    m.lock().unwrap_or_else(|e| e.into_inner())
}

/// The first time `flag` is set.
fn first(flag: &AtomicBool) -> bool {
    !flag.swap(true, Relaxed)
}

/// The root signature and pipeline, made once.
struct Pass {
    root: ID3D12RootSignature,
    pipeline: ID3D12PipelineState,
}

fn pass(device: &ID3D12Device) -> Result<&'static Pass, String> {
    static PASS: OnceLock<Result<Pass, String>> = OnceLock::new();
    PASS.get_or_init(|| {
        let made = (|| {
            let code = crate::host::compile(SOURCE, windows::core::s!("main"), windows::core::s!("cs_5_1"))
                .map_err(|e| format!("its pass did not compile ({e})"))?;
            let ranges = [
                D3D12_DESCRIPTOR_RANGE {
                    RangeType: D3D12_DESCRIPTOR_RANGE_TYPE_SRV,
                    NumDescriptors: 1,
                    BaseShaderRegister: 0,
                    RegisterSpace: 0,
                    OffsetInDescriptorsFromTableStart: 0,
                },
                D3D12_DESCRIPTOR_RANGE {
                    RangeType: D3D12_DESCRIPTOR_RANGE_TYPE_UAV,
                    NumDescriptors: 1,
                    BaseShaderRegister: 0,
                    RegisterSpace: 0,
                    OffsetInDescriptorsFromTableStart: 1,
                },
            ];
            let params = [
                crate::host::root_param_constants(0, 4),
                D3D12_ROOT_PARAMETER {
                    ParameterType: D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
                    Anonymous: D3D12_ROOT_PARAMETER_0 {
                        DescriptorTable: D3D12_ROOT_DESCRIPTOR_TABLE {
                            NumDescriptorRanges: ranges.len() as u32,
                            pDescriptorRanges: ranges.as_ptr(),
                        },
                    },
                    ShaderVisibility: D3D12_SHADER_VISIBILITY_ALL,
                },
            ];
            let root = crate::host::root_signature_from_params(device, &params)
                .map_err(|e| format!("its root signature ({e})"))?;
            // SAFETY: the description points at the live code and root
            // signature through the call.
            let pipeline = unsafe {
                device.CreateComputePipelineState(&D3D12_COMPUTE_PIPELINE_STATE_DESC {
                    pRootSignature: std::mem::transmute_copy(&root),
                    CS: D3D12_SHADER_BYTECODE { pShaderBytecode: code.as_ptr().cast(), BytecodeLength: code.len() },
                    ..Default::default()
                })
            }
            .map_err(|e| format!("its pipeline ({e})"))?;
            Ok(Pass { root, pipeline })
        })();
        if let Err(why) = &made {
            tracing::warn!("Ray Reconstruction: the skin guide's pass was not made: {why}; there is no skin guide");
        }
        made
    })
    .as_ref()
    .map_err(Clone::clone)
}

/// A shader-visible heap of a run's two views (the colour, its guide), held
/// by every list that names it.
struct Heap {
    heap: ID3D12DescriptorHeap,
    cpu: usize,
    gpu: u64,
}

static HEAPS: Mutex<Vec<Arc<Heap>>> = Mutex::new(Vec::new());

/// A heap no run or list holds (its views may be written), or a new one.
fn heap(device: &ID3D12Device) -> Result<Arc<Heap>, String> {
    let mut heaps = lock(&HEAPS);
    if let Some(idle) = heaps.iter().find(|h| Arc::strong_count(h) == 1) {
        return Ok(idle.clone());
    }
    if heaps.len() >= MOST_HEAPS {
        return Err(format!("all {MOST_HEAPS} of its heaps are still in use"));
    }
    // SAFETY: plain creation and queries of a heap.
    let made = unsafe {
        let heap: ID3D12DescriptorHeap = device
            .CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                Type: D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                NumDescriptors: 2,
                Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                NodeMask: 0,
            })
            .map_err(|e| format!("its heap could not be made ({e})"))?;
        Heap {
            cpu: heap.GetCPUDescriptorHandleForHeapStart().ptr,
            gpu: heap.GetGPUDescriptorHandleForHeapStart().ptr,
            heap,
        }
    };
    let made = Arc::new(made);
    heaps.push(made.clone());
    Ok(made)
}

/// The guides at one size, taken in turn. Each has a token, held by the run
/// that writes it and by every list that writes or reads it (as a [`Heap`]
/// is): a guide whose token only the ring holds is idle. `next` is the guide
/// taken last.
struct Ring {
    size: [u32; 2],
    guides: Vec<(ID3D12Resource, Arc<()>)>,
    next: usize,
}

static RING_GUIDES: Mutex<Option<Ring>> = Mutex::new(None);

/// Runs that found every guide still written or read, the ring at its most:
/// they make no guide rather than write one a list may still read. And the
/// guides the ring grew by past [`RING`] for want of an idle one. Since the
/// start (`super::summary`).
pub(crate) static REFUSED: AtomicU64 = AtomicU64::new(0);
pub(crate) static GROWN: AtomicU64 = AtomicU64::new(0);

/// The guide a run takes, of the ring's (`busy`: written or read by a run or
/// a list): the first idle one after `last` (the one taken last), in turn,
/// `last` itself the last tried; `None` if every one is busy.
fn free_slot(busy: &[bool], last: usize) -> Option<usize> {
    (1..=busy.len()).map(|i| (last + i) % busy.len()).find(|&i| !busy[i])
}

/// The render size the last upscaling asked a guide of ([`packed`]), 0 until
/// there was one.
static ASKED: AtomicU64 = AtomicU64::new(0);

fn packed(size: [u32; 2]) -> u64 {
    u64::from(size[0]) << 32 | u64::from(size[1])
}

/// Whether a run into a colour of `size` can give a guide, with `asked` the
/// size upscalings ask for. The title lights skin in other views too (a
/// portrait of 1024x1024, in some interiors a second view of 1728x960 in
/// every frame beside the main one of 1712x960): no upscaling takes those,
/// and they would have the ring made anew twice a frame.
fn useful(asked: u64, size: [u32; 2]) -> bool {
    asked == 0 || asked == packed(size)
}

/// The next idle guide of the ring at `size` ([`free_slot`]; made anew at
/// another size, the old ones go once the lists that named them have run),
/// with its token for the run to hold. Its note goes: it is a new run's now.
/// `None` (counted, said once) where every guide is still written or read
/// and the ring is at its most: a guide is never written while a list may
/// still read it.
fn next_guide(device: &ID3D12Device, size: [u32; 2]) -> Result<Option<(ID3D12Resource, Arc<()>)>, String> {
    let desc = D3D12_RESOURCE_DESC {
        Dimension: D3D12_RESOURCE_DIMENSION_TEXTURE2D,
        Width: u64::from(size[0]),
        Height: size[1],
        DepthOrArraySize: 1,
        MipLevels: 1,
        Format: FORMAT,
        SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
        Flags: D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
        ..Default::default()
    };
    let made = || super::convert::texture(device, &desc, REST, "the skin guide").map(|g| (g, Arc::new(())));
    let mut ring = lock(&RING_GUIDES);
    if ring.as_ref().is_none_or(|r| r.size != size) {
        *ring = None;
        let guides = (0..RING).map(|_| made()).collect::<Result<Vec<_>, _>>()?;
        tracing::info!(
            size = format_args!("{}x{}", size[0], size[1]),
            "Ray Reconstruction: skin guides made ({RING} R16F)"
        );
        *ring = Some(Ring { size, guides, next: 0 });
    }
    let ring = ring.as_mut().ok_or("no skin guides")?;
    // The notes are locked over the choice: an upscaling cannot take a guide
    // ([`take`]) between the look at its token and its note's going.
    let mut finished = lock(&FINISHED);
    let busy: Vec<bool> = ring.guides.iter().map(|(_, token)| Arc::strong_count(token) > 1).collect();
    let slot = match free_slot(&busy, ring.next) {
        Some(slot) => slot,
        None if ring.guides.len() < MOST_GUIDES => {
            ring.guides.push(made()?);
            GROWN.fetch_add(1, Relaxed);
            static SAID: AtomicBool = AtomicBool::new(false);
            if first(&SAID) {
                tracing::info!(
                    "Ray Reconstruction: every skin guide was still written or read; the ring grows, to \
                     {MOST_GUIDES} at most (said once)"
                );
            }
            ring.guides.len() - 1
        }
        None => {
            REFUSED.fetch_add(1, Relaxed);
            static SAID: AtomicBool = AtomicBool::new(false);
            if first(&SAID) {
                tracing::info!(
                    "Ray Reconstruction: all {MOST_GUIDES} skin guides were still written or read; a run made \
                     none rather than write one a list may read (said once, counted)"
                );
            }
            return Ok(None);
        }
    };
    ring.next = slot;
    let (guide, token) = ring.guides[slot].clone();
    finished.retain(|f| f.guide != guide);
    Ok(Some((guide, token)))
}

/// The format a shader reads the title's colour in, by its host texture's.
fn view_format(format: DXGI_FORMAT) -> Option<DXGI_FORMAT> {
    match format {
        DXGI_FORMAT_R16G16B16A16_TYPELESS | DXGI_FORMAT_R16G16B16A16_FLOAT => Some(DXGI_FORMAT_R16G16B16A16_FLOAT),
        DXGI_FORMAT_R32G32B32A32_TYPELESS | DXGI_FORMAT_R32G32B32A32_FLOAT => Some(DXGI_FORMAT_R32G32B32A32_FLOAT),
        DXGI_FORMAT_R11G11B10_FLOAT => Some(DXGI_FORMAT_R11G11B10_FLOAT),
        _ => None,
    }
}

/// Runs under way in any list ([`Run`]).
static RUNS: AtomicUsize = AtomicUsize::new(0);

/// Whether a list has a run under way: the title's barriers and list closes
/// look for a run's end only then.
pub(crate) fn running() -> bool {
    RUNS.load(Relaxed) != 0
}

/// A run of the skin light's draws under way in a list: the colour's
/// brightness stored in `guide`, waiting for the run's end.
pub(crate) struct Run {
    /// The title's colour texture the run draws into.
    pub(crate) target: usize,
    colour: Arc<HostTexture>,
    guide: ID3D12Resource,
    /// The guide's token in the ring ([`Ring`]): held by the run and by the
    /// lists its passes are in.
    token: Arc<()>,
    heap: Arc<Heap>,
    size: [u32; 2],
    frame: u64,
    generation: u64,
}

impl Drop for Run {
    fn drop(&mut self) {
        RUNS.fetch_sub(1, Relaxed);
    }
}

/// Records one of the two passes into `list`: the colour's brightness into
/// the guide (`after` false), or the guide taken from it (`after` true).
/// Nothing is recorded where it fails.
fn record(list: &HostList, run: &Run, after: bool) -> Result<(), String> {
    let device = &crate::host::host().ok_or("no host device")?.device;
    let pass = pass(device)?;
    let words = [run.size[0], run.size[1], u32::from(after), LEAST.to_bits()];
    let [read, back] = crate::barriers::target_read(&run.colour.texture);
    list.keep(&run.guide);
    list.keep(&pass.root);
    list.keep(&pass.pipeline);
    list.hold(Box::new((run.heap.clone(), run.colour.clone(), run.token.clone())));
    crate::cardzones::own(list, CARD_SKIN);
    // SAFETY: an open list; our heap, root signature, pipeline and guide,
    // and the title's colour, alive through the list's run (held and kept
    // above). The colour is in the target layout the title's draws had it
    // in (the caller's word), taken to a read layout and back; the guide
    // rests in REST in every list.
    unsafe {
        crate::barriers::record_textures(list.cmd(), &[read]);
        list.cmd().ResourceBarrier(&[transition(&run.guide, REST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)]);
        list.cmd().SetDescriptorHeaps(&[Some(run.heap.heap.clone())]);
        list.cmd().SetComputeRootSignature(&pass.root);
        list.cmd().SetPipelineState(&pass.pipeline);
        list.cmd().SetComputeRoot32BitConstants(0, words.len() as u32, words.as_ptr().cast(), 0);
        list.cmd().SetComputeRootDescriptorTable(1, D3D12_GPU_DESCRIPTOR_HANDLE { ptr: run.heap.gpu });
        list.cmd().Dispatch(run.size[0].div_ceil(GROUP), run.size[1].div_ceil(GROUP), 1);
        list.cmd().ResourceBarrier(&[transition(&run.guide, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, REST)]);
        crate::barriers::record_textures(list.cmd(), &[back]);
    }
    Ok(())
}

/// Before the first draw of a run into the title's colour `target`, which
/// the draw's targets have in the target layout: its brightness stored, the
/// list's state then the pass's. `None` where no upscaling takes a guide of
/// its size ([`useful`]), or where it could not be (said once).
pub(crate) fn before(list: &HostList, target: usize) -> Option<Run> {
    let begun = (|| {
        let device = &crate::host::host().ok_or("no host device")?.device;
        let colour = crate::resource::host_copy_made(target as crate::object::This).ok_or("the colour has no host copy")?;
        // SAFETY: a live texture.
        let desc = unsafe { colour.texture.GetDesc() };
        let view = view_format(desc.Format).ok_or_else(|| format!("the colour's format {} is not one it reads", desc.Format.0))?;
        if colour.shape() != [1, 1, 1] || desc.SampleDesc.Count != 1 {
            return Err(format!(
                "the colour has {:?} mips, slices and planes and {} samples",
                colour.shape(),
                desc.SampleDesc.Count
            ));
        }
        let size = [desc.Width as u32, desc.Height];
        if !useful(ASKED.load(Relaxed), size) {
            return Ok(None);
        }
        let Some((guide, token)) = next_guide(device, size)? else {
            return Ok(None);
        };
        let heap = heap(device)?;
        // SAFETY: views of live textures into a heap no list holds.
        unsafe {
            let step = device.GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) as usize;
            let srv = D3D12_SHADER_RESOURCE_VIEW_DESC {
                Format: view,
                ViewDimension: D3D12_SRV_DIMENSION_TEXTURE2D,
                Shader4ComponentMapping: D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
                Anonymous: D3D12_SHADER_RESOURCE_VIEW_DESC_0 {
                    Texture2D: D3D12_TEX2D_SRV { MipLevels: 1, ..Default::default() },
                },
            };
            let uav = D3D12_UNORDERED_ACCESS_VIEW_DESC {
                Format: FORMAT,
                ViewDimension: D3D12_UAV_DIMENSION_TEXTURE2D,
                Anonymous: D3D12_UNORDERED_ACCESS_VIEW_DESC_0 { Texture2D: D3D12_TEX2D_UAV::default() },
            };
            device.CreateShaderResourceView(&colour.texture, Some(&srv), D3D12_CPU_DESCRIPTOR_HANDLE { ptr: heap.cpu });
            device.CreateUnorderedAccessView(
                &guide,
                None,
                Some(&uav),
                D3D12_CPU_DESCRIPTOR_HANDLE { ptr: heap.cpu + step },
            );
        }
        RUNS.fetch_add(1, Relaxed);
        let run = Run { target, colour, guide, token, heap, size, frame: super::frame(), generation: super::generation() };
        record(list, &run, false)?;
        Ok::<_, String>(Some(run))
    })();
    static SAID: AtomicBool = AtomicBool::new(false);
    match begun {
        Ok(run) => run,
        Err(why) => {
            if first(&SAID) {
                tracing::warn!("Ray Reconstruction: no skin guide: {why} (said once)");
            }
            None
        }
    }
}

/// Where the run ends, its colour in the target layout still: the stored
/// brightness taken from the colour's, and the guide noted for the
/// upscaling. True if the pass was recorded (the list's state is then its
/// own).
pub(crate) fn after(list: &HostList, run: Run) -> bool {
    let finished = match crate::resource::host_copy_alive(run.target) {
        Some(alive) if Arc::ptr_eq(&alive, &run.colour) => record(list, &run, true),
        _ => Err("the colour's host copy is gone".to_owned()),
    };
    if let Err(why) = finished {
        static SAID: AtomicBool = AtomicBool::new(false);
        if first(&SAID) {
            tracing::warn!("Ray Reconstruction: a skin guide is left unfinished: {why} (said once)");
        }
        return false;
    }
    let at = Note { seq: SEQ.fetch_add(1, Relaxed) + 1, frame: run.frame, generation: run.generation, size: run.size };
    {
        let mut finished = lock(&FINISHED);
        finished.retain(|f| f.guide != run.guide);
        if finished.len() >= RING {
            finished.remove(0);
        }
        finished.push(Finished { at, guide: run.guide.clone(), token: Arc::downgrade(&run.token) });
    }
    static SAID: AtomicBool = AtomicBool::new(false);
    if first(&SAID) {
        tracing::info!(
            size = format_args!("{}x{}", at.size[0], at.size[1]),
            "Ray Reconstruction: the skin light's change is taken for the skin guide (said once)"
        );
    }
    true
}

/// What tells the finished guides apart.
#[derive(Clone, Copy, Debug, PartialEq)]
struct Note {
    /// The order they were finished in.
    seq: u64,
    frame: u64,
    generation: u64,
    size: [u32; 2],
}

struct Finished {
    at: Note,
    guide: ID3D12Resource,
    /// Its token in the ring, not held: a finished guide no list reads is
    /// idle. The upscaling that takes it holds it ([`take`]).
    token: std::sync::Weak<()>,
}

/// The finished guides, the newest last; one a guide, [`RING`] at most.
static FINISHED: Mutex<Vec<Finished>> = Mutex::new(Vec::new());
static SEQ: AtomicU64 = AtomicU64::new(0);

/// The guide an upscaling of `render` in render frame `frame` of
/// `generation` takes, of `notes`: of its size and generation, noted in its
/// frame or the [`FRESH`] - 1 before (none of a later frame: its passes may
/// run after the upscaling); of these its own frame's, else the newest.
fn pick(notes: &[Note], render: [u32; 2], frame: u64, generation: u64) -> Option<usize> {
    notes
        .iter()
        .enumerate()
        .filter(|(_, n)| n.size == render && n.generation == generation && n.frame <= frame && frame - n.frame < FRESH)
        .max_by_key(|(_, n)| (n.frame == frame, n.seq))
        .map(|(i, _)| i)
}

/// The guide for an upscaling of `render` in render frame `frame` of
/// `generation`, recorded into `list`: kept by the list, in the state NGX
/// reads it in.
pub(crate) fn take(list: &HostList, render: [u32; 2], frame: u64, generation: u64) -> Option<ID3D12Resource> {
    ASKED.store(packed(render), Relaxed);
    let (guide, token) = {
        let finished = lock(&FINISHED);
        let notes: Vec<Note> = finished.iter().map(|f| f.at).collect();
        let taken = &finished[pick(&notes, render, frame, generation)?];
        (taken.guide.clone(), taken.token.upgrade())
    };
    list.keep(&guide);
    // (the ring gives the guide to no run before this list has run, [`next_guide`];
    // none where its ring was made anew since, and no run takes it then)
    if let Some(token) = token {
        list.hold(Box::new(token));
    }
    static SAID: AtomicBool = AtomicBool::new(false);
    if first(&SAID) {
        tracing::info!("Ray Reconstruction: the skin guide is given (said once)");
    }
    Some(guide)
}

/// Nothing seen before holds (`super::invalidate`): the notes go, and the
/// guides once the lists that named them have run.
pub(crate) fn forget() {
    lock(&FINISHED).clear();
    *lock(&RING_GUIDES) = None;
    ASKED.store(0, Relaxed);
}

#[cfg(test)]
mod tests {
    use super::*;

    fn note(seq: u64, frame: u64, size: [u32; 2]) -> Note {
        Note { seq, frame, generation: 1, size }
    }

    #[test]
    fn the_upscaling_takes_its_own_frames_guide_of_its_size() {
        let render = [1712, 960];
        let notes = [note(1, 9, render), note(2, 10, render), note(3, 10, [856, 480]), note(4, 9, render)];
        // Its own frame's, though one finished later is there.
        assert_eq!(pick(&notes, render, 10, 1), Some(1));
        // None of its frame: the newest of its size.
        assert_eq!(pick(&[notes[0], notes[3]], render, 10, 1), Some(1));
        assert_eq!(pick(&notes, [856, 480], 10, 1), Some(2));
        assert_eq!(pick(&notes, [640, 360], 10, 1), None);
    }

    #[test]
    fn only_the_upscalings_size_makes_a_guide_once_one_asked() {
        let asked = packed([1712, 960]);
        assert!(useful(asked, [1712, 960]));
        assert!(!useful(asked, [1728, 960]));
        assert!(!useful(asked, [1024, 1024]));
        assert!(!useful(asked, [960, 1712]));
        // Until an upscaling asked, every size may be the one.
        assert!(useful(0, [1712, 960]) && useful(0, [1024, 1024]));
    }

    #[test]
    fn a_stale_later_or_other_generations_guide_is_not_given() {
        let render = [1712, 960];
        let notes = [note(1, 3, render)];
        assert_eq!(pick(&notes, render, 3 + FRESH - 1, 1), Some(0));
        assert_eq!(pick(&notes, render, 3 + FRESH, 1), None);
        assert_eq!(pick(&notes, render, 2, 1), None);
        assert_eq!(pick(&notes, render, 3, 2), None);
    }

    #[test]
    fn a_run_takes_the_next_idle_guide_and_never_a_busy_one() {
        // All idle: the one after the one taken last, in turn.
        assert_eq!(free_slot(&[false; 4], 0), Some(1));
        assert_eq!(free_slot(&[false; 4], 3), Some(0));
        // The next one still written or read is passed over.
        assert_eq!(free_slot(&[false, true, false, false], 0), Some(2));
        assert_eq!(free_slot(&[false, true, true, true], 1), Some(0));
        // The one taken last is tried last, and taken if it alone is idle.
        assert_eq!(free_slot(&[true, false, true, true], 1), Some(1));
        // Every one busy (or none there): none, nothing overwritten.
        assert_eq!(free_slot(&[true; 4], 2), None);
        assert_eq!(free_slot(&[], 0), None);
    }

    #[test]
    fn a_guide_is_busy_while_a_run_or_list_holds_its_token() {
        let ring_token = Arc::new(());
        let idle = |t: &Arc<()>| Arc::strong_count(t) == 1;
        assert!(idle(&ring_token));
        // The run, and the list its passes are in.
        let run = ring_token.clone();
        let list = run.clone();
        drop(run);
        assert!(!idle(&ring_token));
        // A finished note does not hold it; the upscaling that takes it does.
        let note = Arc::downgrade(&ring_token);
        drop(list);
        assert!(idle(&ring_token));
        let upscaling = note.upgrade().expect("the ring holds it");
        assert!(!idle(&ring_token));
        drop(upscaling);
        assert!(idle(&ring_token));
    }

    #[test]
    fn the_resolves_and_their_colours_are_known() {
        assert!(RESOLVES.iter().all(|hash| resolve(hash)));
        assert!(!resolve("441c0b3940ddfa2d"));
        assert_eq!(view_format(DXGI_FORMAT_R16G16B16A16_TYPELESS), Some(DXGI_FORMAT_R16G16B16A16_FLOAT));
        assert_eq!(view_format(DXGI_FORMAT_R11G11B10_FLOAT), Some(DXGI_FORMAT_R11G11B10_FLOAT));
        assert_eq!(view_format(DXGI_FORMAT_R8G8B8A8_UNORM), None);
    }
}
