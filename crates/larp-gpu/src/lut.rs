// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! A look (a `.cube` table) over the title's picture, before its HUD.
//!
//! Once a frame the title works out a table of 64 by 64 by 64 entries: for
//! every colour of the scene, after its own grading, what its film curve makes
//! of it. Its picture pass looks each pixel up there, then adds grain and the
//! vignette; the HUD comes much later. [`after`] lays the look over that table,
//! in the title's list right behind the dispatch that made it: 262144 entries
//! instead of millions of pixels, and no shader of the title's is touched.
//!
//! Which dispatch that is, the hook around the title's call says
//! ([`next_is_the_table`], [`table_done`]; `larp_hle::picture`). With no look
//! asked, each of the two sides reads one number ([`wanted`]) and goes on.
//!
//! The look's entries and the program are brought to the card on a thread of
//! their own, with a copy queue of their own, when the first table after a
//! choice comes by; until they are there (a few milliseconds) the picture stays
//! as it was. The title's table is copied, and the look is worked out from the
//! copy back into it (`lut/lut.hlsl`). It stands in the layout the title's own
//! dispatch just wrote it in and is left in that layout. What keeps a look from
//! the picture for good, [`trouble`] says.

use std::cell::Cell;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering::Relaxed};
use std::sync::{Arc, Mutex, OnceLock};

use windows::Win32::Foundation::{CloseHandle, WAIT_OBJECT_0};
use windows::Win32::Graphics::Direct3D12::*;
use windows::Win32::Graphics::Dxgi::Common::*;
use windows::Win32::Graphics::Dxgi::{DXGI_ERROR_UNSUPPORTED, DXGI_ERROR_WAIT_TIMEOUT};
use windows::Win32::System::Threading::{CreateEventW, WaitForSingleObject};
use windows::core::{Error, Result, s};

use crate::barriers::{ACCESS_COPY_DEST, ACCESS_COPY_SOURCE, LAYOUT_COMMON, LAYOUT_UNORDERED_ACCESS};
use crate::host::HostList;

/// A look: `edge` entries along each axis, red running fastest; its first and
/// last entry stand for the colours `low` and `high`.
#[derive(Debug, Clone, PartialEq)]
pub struct Look {
    pub name: String,
    pub edge: u32,
    pub low: [f32; 3],
    pub high: [f32; 3],
    pub entries: Vec<[f32; 3]>,
}

/// What the title's table holds.
#[derive(Debug, Clone, Copy, PartialEq)]
pub enum Holds {
    /// Rec.709 with this gamma (that of the title's settings, 2.4 as they come), for an ordinary
    /// screen.
    Screen { gamma: f32 },
    /// Linear light in Rec.709, for an HDR10 screen.
    Light,
}

/// How much of the look is asked, 0 to 1, as an `f32`'s bits; 0 is off.
static STRENGTH: AtomicU32 = AtomicU32::new(0);
/// The look asked, and the last one whose entries were on the card: it stays until those of the
/// next are there.
static CHOSEN: Mutex<[Option<Arc<Chosen>>; 2]> = Mutex::new([None, None]);
/// A look was laid over a table since the start.
static LAID: AtomicBool = AtomicBool::new(false);
static GIVEN_UP: OnceLock<String> = OnceLock::new();
/// The title's calls in a row in which no table was found.
static MISSED: AtomicU32 = AtomicU32::new(0);
/// So many are none of those in which the title rightly makes none (while it loads): it has none
/// this layer knows.
const TOO_MANY: u32 = 600;
/// How often the entries of a look are sent for, and how long after the last time.
const TRIES: u32 = 3;
const NEXT_TRY: std::time::Duration = std::time::Duration::from_secs(1);

thread_local! {
    /// The title is in its call that makes the table on this thread.
    static MAKING: Cell<Option<Holds>> = const { Cell::new(None) };
}

struct Chosen {
    look: Look,
    /// The entries are sent for, and how often that has failed.
    asked: AtomicBool,
    tried: AtomicU32,
    /// The entries on the card, once they are there, or why they are not going to be.
    card: OnceLock<ID3D12Resource>,
    lost: OnceLock<String>,
}

impl Chosen {
    fn new(look: Look) -> Chosen {
        Chosen { look, asked: AtomicBool::new(false), tried: AtomicU32::new(0), card: OnceLock::new(), lost: OnceLock::new() }
    }

    /// The entries did not get there. Whether they are to be sent for again; after a few times
    /// they are not.
    fn failed(&self, why: String) -> bool {
        tracing::warn!(look = self.look.name, "look: its entries did not reach the card ({why})");
        let again = self.tried.fetch_add(1, Relaxed) + 1 < TRIES;
        if !again {
            let _ = self.lost.set(why);
        }
        again
    }
}

/// Whether a look is asked at all.
#[inline(always)]
pub fn wanted() -> bool {
    STRENGTH.load(Relaxed) != 0
}

/// How much of the look is laid over the picture, 0 (off) to 1.
pub fn strength(part: f32) {
    let part = if part.is_finite() { part.clamp(0.0, 1.0) } else { 0.0 };
    // (+ 0.0: a negative zero would be a number other than 0.)
    STRENGTH.store((part + 0.0).to_bits(), Relaxed);
}

/// The look from now on, or none.
pub fn show(look: Option<Look>) {
    let fits = |l: &Look| l.edge >= 2 && l.entries.len() as u64 == u64::from(l.edge).pow(3);
    let chosen = look.filter(fits).map(|look| Arc::new(Chosen::new(look)));
    let mut now = CHOSEN.lock().unwrap_or_else(|e| e.into_inner());
    if chosen.is_none() {
        now[1] = None;
    }
    now[0] = chosen;
}

/// The title is about to make its table on this thread, which will hold `holds`.
pub fn next_is_the_table(holds: Holds) {
    MAKING.set(Some(holds));
}

/// The title's call that makes the table is over, whether or not one was seen.
pub fn table_done() {
    if MAKING.take().is_some() && wanted() && MISSED.fetch_add(1, Relaxed) + 1 == TOO_MANY {
        tracing::warn!("look: the title makes no tone table this layer knows, the picture stays the title's");
    }
}

/// Whether the title is in that call on this thread.
pub(crate) fn making() -> bool {
    MAKING.get().is_some()
}

/// What keeps the look chosen from the picture, if something does and it will not pass.
pub fn trouble() -> Option<String> {
    let lost = || CHOSEN.lock().unwrap_or_else(|e| e.into_inner())[0].as_ref().and_then(|c| c.lost.get().cloned());
    let missed = || (MISSED.load(Relaxed) >= TOO_MANY).then(|| "the game's tone table was not found".to_owned());
    GIVEN_UP.get().cloned().or_else(lost).or_else(missed)
}

fn give_up(why: String) {
    if GIVEN_UP.set(why.clone()).is_ok() {
        tracing::warn!("look: given up for the run, the picture stays the title's: {why}");
    }
}

/// Whether a texture of this kind can be a table of colours: a cube of entries.
fn a_table(desc: &D3D12_RESOURCE_DESC) -> bool {
    let side = desc.Height;
    desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D
        && desc.Width == u64::from(side)
        && u32::from(desc.DepthOrArraySize) == side
        && (2..=256).contains(&side)
}

/// A dispatch of the title's was recorded; `stored` gives the texture it wrote. If it made the
/// tone table, the look is laid over it; another one is let by.
#[cold]
pub(crate) fn after(list: &HostList, state: &mut crate::draw::State, stored: Option<&ID3D12Resource>) {
    // SAFETY: a live resource.
    let Some(table) = stored.filter(|t| a_table(&unsafe { t.GetDesc() })) else { return };
    let (Some(holds), Some(host)) = (MAKING.take(), crate::host::host()) else { return };
    MISSED.store(0, Relaxed);
    if GIVEN_UP.get().is_some() {
        return;
    }
    let Some(chosen) = on_the_card(|asked| bring(&host.device, asked)) else { return };
    let (Some(entries), Some(Some(pass))) = (chosen.card.get(), PASS.get()) else { return };
    crate::cardzones::own(list, "layer: look over the tone table");
    #[cfg(feature = "diagnostics")]
    list.note_op(|| "a look (ours): the tone table copied, the look laid over it".to_owned());
    // SAFETY: an open list; the title's table, live and written as unordered access by the
    // dispatch before; the list keeps the rest until it has run.
    match unsafe { pass.record(&host.device, list.cmd(), table, entries, &chosen.look, holds) } {
        Ok(copy) => {
            list.keep(&copy);
            list.keep(entries);
            state.after_foreign(list);
            if !LAID.swap(true, Relaxed) {
                tracing::info!(look = chosen.look.name, edge = chosen.look.edge, ?holds, "look: laid over the title's tone table");
            }
        }
        Err(e) => give_up(e.to_string()),
    }
}

/// The look to lay over the table now: the one asked if its entries are on the card, else the
/// one before it; those of a look just asked are sent for by `bring`.
fn on_the_card(bring: impl FnOnce(Arc<Chosen>)) -> Option<Arc<Chosen>> {
    let mut now = CHOSEN.lock().unwrap_or_else(|e| e.into_inner());
    let asked = now[0].clone()?;
    if asked.card.get().is_some() {
        now[1] = Some(asked.clone());
        return Some(asked);
    }
    if asked.lost.get().is_some() {
        // (The menu says that it cannot be shown: then no other is either.)
        now[1] = None;
        return None;
    }
    let before = now[1].clone();
    drop(now);
    if !asked.asked.swap(true, Relaxed) {
        bring(asked);
    }
    before
}

/// Brings a look's entries and, the first time, the program to the card, on a thread of its own.
fn bring(device: &ID3D12Device, chosen: Arc<Chosen>) {
    let device = device.clone();
    let work = move || {
        let pass = PASS.get_or_init(|| Pass::new(&device).map_err(|e| give_up(format!("its program ({e})"))).ok());
        if pass.is_none() {
            return;
        }
        // SAFETY: our own queue, list and memory; waited for below.
        match unsafe { to_card(&device, &chosen.look) } {
            Ok(card) => {
                crate::hostmem::committed(crate::hostmem::Pool::Sharpen, &heap_of(D3D12_HEAP_TYPE_DEFAULT), &card);
                let _ = chosen.card.set(card);
            }
            Err(e) => {
                if chosen.failed(e.to_string()) {
                    std::thread::sleep(NEXT_TRY);
                    chosen.asked.store(false, Relaxed);
                }
            }
        }
    };
    if let Err(e) = std::thread::Builder::new().name("legend-look".to_owned()).spawn(work) {
        give_up(format!("no thread ({e})"));
    }
}

fn heap_of(kind: D3D12_HEAP_TYPE) -> D3D12_HEAP_PROPERTIES {
    D3D12_HEAP_PROPERTIES { Type: kind, ..Default::default() }
}

fn buffer(device: &ID3D12Device, kind: D3D12_HEAP_TYPE, bytes: u64) -> Result<ID3D12Resource> {
    let desc = D3D12_RESOURCE_DESC {
        Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
        Width: bytes,
        Height: 1,
        DepthOrArraySize: 1,
        MipLevels: 1,
        SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
        Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        ..Default::default()
    };
    let state = if kind == D3D12_HEAP_TYPE_UPLOAD { D3D12_RESOURCE_STATE_GENERIC_READ } else { D3D12_RESOURCE_STATE_COMMON };
    let mut made = None;
    // SAFETY: plain creation; the description lives through the call.
    unsafe { device.CreateCommittedResource(&heap_of(kind), D3D12_HEAP_FLAG_NONE, &desc, state, None, &mut made)? };
    made.ok_or_else(Error::empty)
}

/// The look's entries in memory of the card's own.
///
/// # Safety
/// `device` is live.
unsafe fn to_card(device: &ID3D12Device, look: &Look) -> Result<ID3D12Resource> {
    let bytes = size_of_val(look.entries.as_slice());
    let from = buffer(device, D3D12_HEAP_TYPE_UPLOAD, bytes as u64)?;
    let card = buffer(device, D3D12_HEAP_TYPE_DEFAULT, bytes as u64)?;
    let copies = D3D12_COMMAND_LIST_TYPE_COPY;
    // SAFETY: the mapped memory is `bytes` long; everything the queue uses lives until the fence
    // says it is done, or is leaked if it never does.
    unsafe {
        let mut at = std::ptr::null_mut();
        from.Map(0, Some(&D3D12_RANGE::default()), Some(&mut at))?;
        std::ptr::copy_nonoverlapping(look.entries.as_ptr().cast::<u8>(), at.cast::<u8>(), bytes);
        from.Unmap(0, None);
        let queue: ID3D12CommandQueue = device.CreateCommandQueue(&D3D12_COMMAND_QUEUE_DESC { Type: copies, ..Default::default() })?;
        let memory: ID3D12CommandAllocator = device.CreateCommandAllocator(copies)?;
        let list: ID3D12GraphicsCommandList = device.CreateCommandList(0, copies, &memory, None)?;
        let fence: ID3D12Fence = device.CreateFence(0, D3D12_FENCE_FLAG_NONE)?;
        list.CopyBufferRegion(&card, 0, &from, 0, bytes as u64);
        list.Close()?;
        let event = CreateEventW(None, false, false, None)?;
        queue.ExecuteCommandLists(&[Some(windows::core::Interface::cast(&list)?)]);
        let there = queue
            .Signal(&fence, 1)
            .and_then(|()| fence.SetEventOnCompletion(1, event))
            .map(|()| WaitForSingleObject(event, 10_000) == WAIT_OBJECT_0 && fence.GetCompletedValue() == 1);
        let _ = CloseHandle(event);
        if matches!(there, Ok(true)) {
            return Ok(card);
        }
        // Nobody knows whether the card still reads it.
        std::mem::forget((from, card, queue, memory, list, fence));
        there.and(Err(Error::new(DXGI_ERROR_WAIT_TIMEOUT, "the card did not copy it in time")))
    }
}

/// `Asked` in `lut/lut.hlsl`.
#[repr(C)]
#[derive(Debug, Clone, Copy, PartialEq)]
struct Asked {
    strength: f32,
    light: u32,
    side: u32,
    edge: u32,
    low: [f32; 3],
    to_look: f32,
    per: [f32; 3],
    unused1: f32,
}

const ASKED: u32 = (size_of::<Asked>() / 4) as u32;
const _: () = assert!(ASKED == 12);

/// The gamma looks are made for.
const LOOKS: f32 = 2.4;

impl Asked {
    fn of(look: &Look, strength: f32, holds: Holds, side: u32) -> Asked {
        let gamma = match holds {
            // (1.6 and up in the title's settings.)
            Holds::Screen { gamma } if (1.0..=4.0).contains(&gamma) => gamma,
            _ => LOOKS,
        };
        Asked {
            strength,
            light: u32::from(holds == Holds::Light),
            side,
            edge: look.edge,
            low: look.low,
            to_look: gamma / LOOKS,
            per: std::array::from_fn(|i| 1.0 / (look.high[i] - look.low[i])),
            unused1: 0.0,
        }
    }
}

/// Threads of a group along each axis (`lut/lut.hlsl`).
const GROUP: u32 = 4;
/// Pairs of views kept apart: a list still running has the views of its pass to itself.
const PASSES: u32 = 32;
/// The first subresource, as a barrier's range.
const FIRST: [u32; 6] = [0; 6];

static PASS: OnceLock<Option<Pass>> = OnceLock::new();

/// The program, its views and the copy of the title's table.
struct Pass {
    root: ID3D12RootSignature,
    program: ID3D12PipelineState,
    views: ID3D12DescriptorHeap,
    step: u32,
    next: AtomicU32,
    copy: Mutex<Option<ID3D12Resource>>,
}

// SAFETY: D3D12's device objects may be used from any thread.
unsafe impl Send for Pass {}
// SAFETY: as above.
unsafe impl Sync for Pass {}

impl Pass {
    fn new(device: &ID3D12Device) -> Result<Pass> {
        let code = crate::host::compile(include_str!("lut/lut.hlsl"), s!("main"), s!("cs_5_1"))?;
        let one = |kind, at| D3D12_DESCRIPTOR_RANGE {
            RangeType: kind,
            NumDescriptors: 1,
            OffsetInDescriptorsFromTableStart: at,
            ..Default::default()
        };
        let pair = [one(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 0), one(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1)];
        let views = D3D12_ROOT_PARAMETER {
            ParameterType: D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE,
            Anonymous: D3D12_ROOT_PARAMETER_0 {
                DescriptorTable: D3D12_ROOT_DESCRIPTOR_TABLE {
                    NumDescriptorRanges: pair.len() as u32,
                    pDescriptorRanges: pair.as_ptr(),
                },
            },
            ShaderVisibility: D3D12_SHADER_VISIBILITY_ALL,
        };
        let root = crate::host::root_signature_from_params(
            device,
            &[
                crate::host::root_param_constants(0, ASKED),
                crate::host::root_param_descriptor(D3D12_ROOT_PARAMETER_TYPE_SRV, 1),
                views,
            ],
        )?;
        let kind = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        // SAFETY: the descriptions and what they name live through the calls; the root
        // signature is lent to the description and not given away.
        unsafe {
            let program = device.CreateComputePipelineState(&D3D12_COMPUTE_PIPELINE_STATE_DESC {
                pRootSignature: std::mem::transmute_copy(&root),
                CS: D3D12_SHADER_BYTECODE { pShaderBytecode: code.as_ptr().cast(), BytecodeLength: code.len() },
                ..Default::default()
            })?;
            let views = device.CreateDescriptorHeap(&D3D12_DESCRIPTOR_HEAP_DESC {
                Type: kind,
                NumDescriptors: 2 * PASSES,
                Flags: D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,
                NodeMask: 0,
            })?;
            let step = device.GetDescriptorHandleIncrementSize(kind);
            Ok(Pass { root, program, views, step, next: AtomicU32::new(0), copy: Mutex::new(None) })
        }
    }

    /// The copy of a table like `desc`: the one there is, if it is like it, else a new one; an
    /// error for a format shaders cannot read and write here.
    fn copy(&self, device: &ID3D12Device, desc: &D3D12_RESOURCE_DESC) -> Result<ID3D12Resource> {
        let mut copy = self.copy.lock().unwrap_or_else(|e| e.into_inner());
        let like = |c: &&ID3D12Resource| {
            // SAFETY: a live resource.
            let d = unsafe { c.GetDesc() };
            (d.Width, d.Height, d.DepthOrArraySize, d.Format) == (desc.Width, desc.Height, desc.DepthOrArraySize, desc.Format)
        };
        if let Some(c) = copy.as_ref().filter(like) {
            return Ok(c.clone());
        }
        if !can(device, desc.Format) {
            let why = format!("the card cannot read and write a tone table of format {}", desc.Format.0);
            return Err(Error::new(DXGI_ERROR_UNSUPPORTED, why));
        }
        let wanted = D3D12_RESOURCE_DESC {
            Alignment: 0,
            MipLevels: 1,
            Layout: D3D12_TEXTURE_LAYOUT_UNKNOWN,
            Flags: D3D12_RESOURCE_FLAG_NONE,
            ..*desc
        };
        let heap = heap_of(D3D12_HEAP_TYPE_DEFAULT);
        let mut made = None;
        // SAFETY: plain creation; the description lives through the call.
        unsafe {
            device.CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &wanted, D3D12_RESOURCE_STATE_COMMON, None, &mut made)?;
        }
        let made: ID3D12Resource = made.ok_or_else(Error::empty)?;
        crate::hostmem::committed(crate::hostmem::Pool::Sharpen, &heap, &made);
        *copy = Some(made.clone());
        Ok(made)
    }

    /// Lays `look`, whose entries are in `entries`, over `table`; gives the copy the list has to
    /// keep. The list's heaps, compute root signature and program are ours afterwards.
    ///
    /// # Safety
    /// `list` is open and outlived by what it names; `table` is in the unordered access layout.
    unsafe fn record(
        &self,
        device: &ID3D12Device,
        list: &ID3D12GraphicsCommandList,
        table: &ID3D12Resource,
        entries: &ID3D12Resource,
        look: &Look,
        holds: Holds,
    ) -> Result<ID3D12Resource> {
        // SAFETY: a live resource.
        let desc = unsafe { table.GetDesc() };
        let side = desc.Height;
        let copy = self.copy(device, &desc)?;
        let asked = Asked::of(look, f32::from_bits(STRENGTH.load(Relaxed)), holds, side);
        let at = 2 * self.step * (self.next.fetch_add(1, Relaxed) % PASSES);
        let whole = |texture: &ID3D12Resource| D3D12_TEXTURE_COPY_LOCATION {
            // SAFETY: lent for the call, never released.
            pResource: unsafe { std::mem::transmute_copy(texture) },
            Type: D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX,
            Anonymous: D3D12_TEXTURE_COPY_LOCATION_0 { SubresourceIndex: 0 },
        };
        let read = D3D12_SHADER_RESOURCE_VIEW_DESC {
            Format: desc.Format,
            ViewDimension: D3D12_SRV_DIMENSION_TEXTURE3D,
            Shader4ComponentMapping: D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING,
            Anonymous: D3D12_SHADER_RESOURCE_VIEW_DESC_0 { Texture3D: D3D12_TEX3D_SRV { MipLevels: 1, ..Default::default() } },
        };
        let write = D3D12_UNORDERED_ACCESS_VIEW_DESC {
            Format: desc.Format,
            ViewDimension: D3D12_UAV_DIMENSION_TEXTURE3D,
            Anonymous: D3D12_UNORDERED_ACCESS_VIEW_DESC_0 { Texture3D: D3D12_TEX3D_UAV { MipSlice: 0, FirstWSlice: 0, WSize: side } },
        };
        // The copy waits for the title's dispatch, the look's writes for the copy.
        let [table_out, table_back] = crate::barriers::around(table, FIRST, LAYOUT_UNORDERED_ACCESS, ACCESS_COPY_SOURCE);
        let [copy_in, copy_back] = crate::barriers::around(&copy, FIRST, LAYOUT_COMMON, ACCESS_COPY_DEST);
        // SAFETY: the caller's promise; two views in our own heap; constants of the root
        // signature's number.
        unsafe {
            let first = self.views.GetCPUDescriptorHandleForHeapStart().ptr + at as usize;
            let [reads, writes] = [first, first + self.step as usize].map(|ptr| D3D12_CPU_DESCRIPTOR_HANDLE { ptr });
            device.CreateShaderResourceView(&copy, Some(&read), reads);
            crate::shows::wrote(reads, Some(&copy), "as the look's view of its copy of the tone table");
            device.CreateUnorderedAccessView(table, None::<&ID3D12Resource>, Some(&write), writes);
            crate::shows::wrote(writes, Some(table), "as the look's view of the tone table");
            crate::barriers::record_textures(list, &[table_out, copy_in]);
            list.CopyTextureRegion(&whole(&copy), 0, 0, 0, &whole(table), None);
            crate::barriers::record_textures(list, &[table_back, copy_back]);
            list.SetDescriptorHeaps(&[Some(self.views.clone())]);
            list.SetComputeRootSignature(&self.root);
            list.SetPipelineState(&self.program);
            list.SetComputeRoot32BitConstants(0, ASKED, (&raw const asked).cast(), 0);
            list.SetComputeRootShaderResourceView(1, entries.GetGPUVirtualAddress());
            let views = self.views.GetGPUDescriptorHandleForHeapStart().ptr + u64::from(at);
            list.SetComputeRootDescriptorTable(2, D3D12_GPU_DESCRIPTOR_HANDLE { ptr: views });
            let groups = side.div_ceil(GROUP);
            list.Dispatch(groups, groups, groups);
        }
        Ok(copy)
    }
}

/// Whether shaders here can read textures of `format` and write them entry by entry.
fn can(device: &ID3D12Device, format: DXGI_FORMAT) -> bool {
    let mut answer = D3D12_FEATURE_DATA_FORMAT_SUPPORT { Format: format, ..Default::default() };
    let size = size_of_val(&answer) as u32;
    // SAFETY: a question answered into a structure of its size.
    let asked = unsafe { device.CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, (&raw mut answer).cast(), size) };
    let (reads, writes) = (D3D12_FORMAT_SUPPORT1_SHADER_LOAD | D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW, D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
    asked.is_ok() && answer.Support1.contains(reads) && answer.Support2.contains(writes)
}

#[cfg(test)]
mod tests;
