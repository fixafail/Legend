//! Water and glass for Ray Reconstruction's guides, after Foxhound's beer
//! 0.13.0 (`beer-gpu`'s `rr::guides::water` and `rr::guides::glass`).
//!
//! The title draws its water and its glass after the G-buffer pass, so where
//! either stands in front of the G-buffer's surface the guides were of what
//! is behind it: a lake's bed (rough, with no hit distance of its own), the
//! room behind a window. Ray Reconstruction then smears the water's and the
//! pane's reflections away. Two of the title's programs read the layers
//! themselves, and the guide pass (`convert.hlsl`'s `layer_at`) takes, where
//! a layer is in front of the G-buffer's surface, the layer's normal,
//! roughness and reflectance (F0 0.02 for water, 0.04 for glass, as beer
//! has them), its depth (the reflector the specular motion starts from),
//! and its own rays' distance. Behind a reflecting pane the room's diffuse
//! albedo is darkened, as beer does, so that its edges are less likely to
//! be rebuilt over the reflection.
//!
//! - The water ray pre-pass ([`WATER_PRE_PASSES`], with its screen-space
//!   form) reads the water surface, an RGBA8 target at its table 1's dword
//!   72: an octahedral normal in 12:12 bits of red, green and blue, and the
//!   roughness, `(alpha & 63) / 63` plus a bias of the frame (the frame
//!   constants, table 0's dword 1032, at byte 0x264). It reads the water's
//!   depth at dword 24 and writes its rays' distances at dword 120 (`.x`,
//!   below 0 for a ray that left the scene). The normal's x is in the lower
//!   12 bits, as the G-buffer's (`convert.hlsl`'s `oct24`): the program's
//!   own decoding (0x338 to 0x42c) builds its tangent frame with them as x.
//!   Beer reads them as y. The water resolve ([`WATER_RESOLVE`]) reads each
//!   ray's word at its table 1's dword 40 (all ones: none; bit 29: not
//!   traced this frame).
//! - The alpha resolve ([`GLASS_RESOLVE`]) reads the glass layer at table
//!   0's dword 936, two words a pixel: an octahedral normal in 12:12 bits of
//!   the first one's three low bytes (x lower), the roughness in its top
//!   byte's low five bits as `n / 31`, and the glass's depth as the second
//!   word. It reads the glass rays' distances at its table 1's dword 16 and
//!   their words at dword 40 (a ray of this frame has bit 31 set and bit 29
//!   clear).
//!
//! Each program's views are noted where it is executed ([`noted`]): which
//! title textures and their host copies, in which render frame. The guide
//! pass reads them where the upscaler is dispatched ([`found`]), as it reads
//! the G-buffer (`super::gbuffer`): the host copies in place, named on the
//! dispatch's list as read, and held by it until it has run. A note of this
//! render frame or the one before, of the same generation, is taken
//! ([`FRESH`]): threads record the programs and the dispatch in either
//! order, a frame's textures are the same objects from frame to frame, and
//! the queue runs the lists in the title's order. A texture the title has
//! released or replaced since is not taken, nor one of another format or
//! size than the guide pass reads.

use std::sync::atomic::{AtomicBool, Ordering::Relaxed};
use std::sync::{Arc, Mutex};

use windows::Win32::Graphics::Direct3D12::*;
use windows::Win32::Graphics::Dxgi::Common::*;

use crate::descriptor::View;
use crate::host::HostList;
use crate::resource::HostTexture;

/// The water ray pre-pass and its screen-space form.
pub(crate) const WATER_PRE_PASSES: [&str; 2] = ["049459e0c78e0d50", "11276d0c8bbe180a"];
/// `CS_TemporalResolveWater`.
pub(crate) const WATER_RESOLVE: &str = "441c0b3940ddfa2d";
/// `CS_TemporalResolveAlpha`.
pub(crate) const GLASS_RESOLVE: &str = "1069ceb574bc92ca";

/// The views, by table root parameter and dword: the water pre-passes'.
pub(crate) const WATER_SURFACE: (usize, u64) = (1, 72);
pub(crate) const WATER_DEPTH: (usize, u64) = (1, 24);
pub(crate) const WATER_DISTANCE: (usize, u64) = (1, 120);
pub(crate) const FRAME_CONSTANTS: (usize, u64) = (0, 1032);
/// The byte of the frame constants the water's roughness bias is at.
pub(crate) const BIAS_AT: u64 = 0x264;
/// Both resolves': their rays' words.
pub(crate) const RAYS: (usize, u64) = (1, 40);
/// The alpha resolve's.
pub(crate) const GLASS_LAYER: (usize, u64) = (0, 936);
pub(crate) const GLASS_DISTANCE: (usize, u64) = (1, 16);

/// The render frames a note is taken for: its own and the one after.
const FRESH: u64 = 2;

/// A title texture a program read or wrote, and its host copy then.
#[derive(Clone)]
struct Tex {
    address: usize,
    copy: Arc<HostTexture>,
}

/// The water pre-pass's views.
#[derive(Clone)]
struct WaterNote {
    surface: Tex,
    depth: Tex,
    distance: Tex,
    /// The frame's roughness bias, as title memory held it.
    bias: Option<f32>,
}

/// The alpha resolve's views.
#[derive(Clone)]
struct GlassNote {
    layer: Tex,
    distance: Tex,
    rays: Option<Tex>,
}

/// A note and the render frame and generation it was made in.
#[derive(Clone)]
struct Noted<T> {
    frame: u64,
    generation: u64,
    of: T,
}

static WATER: Mutex<Option<Noted<WaterNote>>> = Mutex::new(None);
static WATER_RAYS: Mutex<Option<Noted<Tex>>> = Mutex::new(None);
static GLASS: Mutex<Option<Noted<GlassNote>>> = Mutex::new(None);

/// Whether the compute program `hash` is one whose views are noted here.
pub(crate) fn notes(hash: &str) -> bool {
    WATER_PRE_PASSES.contains(&hash) || hash == WATER_RESOLVE || hash == GLASS_RESOLVE
}

/// After an execution of `hash`, one of [`notes`]': its views, as `view`
/// gives what a table root parameter's dword names.
pub(crate) fn noted(hash: &str, view: impl Fn((usize, u64)) -> Option<View>) {
    // The title texture a view names and its host copy, which the program's
    // use of it made.
    let tex = |at| {
        let address = match view(at) {
            Some(View::Shader(resource, _) | View::Unordered(resource, _, _)) => resource,
            _ => return None,
        };
        let copy = crate::resource::host_copy_made(address as crate::object::This)?;
        Some(Tex { address, copy })
    };
    if WATER_PRE_PASSES.contains(&hash) {
        let (Some(surface), Some(depth), Some(distance)) = (tex(WATER_SURFACE), tex(WATER_DEPTH), tex(WATER_DISTANCE))
        else {
            unnoted(hash, &view, &[WATER_SURFACE, WATER_DEPTH, WATER_DISTANCE]);
            return;
        };
        let water = WaterNote { surface, depth, distance, bias: bias(&view) };
        let bias = water.bias;
        if lock(&WATER).replace(now(water)).is_none() {
            tracing::info!(hash, ?bias, "Ray Reconstruction: the water's layer noted at its ray pre-pass");
        }
    } else if hash == WATER_RESOLVE {
        if let Some(rays) = tex(RAYS) {
            *lock(&WATER_RAYS) = Some(now(rays));
        }
    } else if hash == GLASS_RESOLVE {
        let (Some(layer), Some(distance)) = (tex(GLASS_LAYER), tex(GLASS_DISTANCE)) else {
            unnoted(hash, &view, &[GLASS_LAYER, GLASS_DISTANCE]);
            return;
        };
        if lock(&GLASS).replace(now(GlassNote { layer, distance, rays: tex(RAYS) })).is_none() {
            tracing::info!(hash, "Ray Reconstruction: the glass layer noted at the alpha resolve");
        }
    }
}

/// Says once for each of the four programs what its views at `at` were,
/// where one of them was not a title texture with a host copy.
fn unnoted(hash: &str, view: &impl Fn((usize, u64)) -> Option<View>, at: &[(usize, u64)]) {
    static SAID: [AtomicBool; 4] = [const { AtomicBool::new(false) }; 4];
    let Some(i) = WATER_PRE_PASSES.into_iter().chain([WATER_RESOLVE, GLASS_RESOLVE]).position(|h| h == hash) else {
        return;
    };
    if SAID[i].swap(true, Relaxed) {
        return;
    }
    let kinds: Vec<&str> = at
        .iter()
        .map(|&at| match view(at) {
            Some(View::Shader(..)) => "shader",
            Some(View::Unordered(..)) => "unordered",
            Some(View::Placed(..)) => "placed",
            Some(_) => "other",
            None => "none",
        })
        .collect();
    tracing::info!(hash, ?at, ?kinds, "Ray Reconstruction: a layer's views not noted: not title textures with host copies (said once)");
}

/// `of`, noted in this render frame and generation.
fn now<T>(of: T) -> Noted<T> {
    Noted { frame: super::frame(), generation: super::generation(), of }
}

/// The water's roughness bias of the frame, from the frame constants' bytes
/// in title memory; none where the card holds them (`crate::regions`: the
/// title's memory is stale there).
fn bias(view: &impl Fn((usize, u64)) -> Option<View>) -> Option<f32> {
    let Some(View::Constant(address, size)) = view(FRAME_CONSTANTS) else { return None };
    if u64::from(size) < BIAS_AT + 4 {
        return None;
    }
    let at = (address + BIAS_AT) as usize;
    if crate::regions::touches_taken(at, 4) {
        return None;
    }
    let mut bytes = [0u8; 4];
    crate::host::read_into(at as *const u8, &mut bytes).then(|| f32::from_le_bytes(bytes))
}

fn lock<T>(m: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    m.lock().unwrap_or_else(|e| e.into_inner())
}

/// The title's frame reset ([`super::invalidate`]): no note is taken again.
pub(crate) fn forget() {
    *lock(&WATER) = None;
    *lock(&WATER_RAYS) = None;
    *lock(&GLASS) = None;
}

/// The water's textures for a dispatch, made readable on its list.
pub(crate) struct Water {
    pub surface: ID3D12Resource,
    pub depth: ID3D12Resource,
    /// The format the depth is read in.
    pub depth_format: DXGI_FORMAT,
    pub distance: ID3D12Resource,
    /// The rays' words, of the distances' size.
    pub rays: Option<ID3D12Resource>,
    /// The frame's roughness bias: 0 where it was not read or is not a
    /// number from -1 to 1.
    pub bias: f32,
}

/// The glass's textures for a dispatch, made readable on its list.
pub(crate) struct Glass {
    pub layer: ID3D12Resource,
    pub distance: ID3D12Resource,
    /// The rays' words, of the distances' size.
    pub rays: Option<ID3D12Resource>,
}

/// What a dispatch has of the two layers.
pub(crate) struct Found {
    pub water: Option<Water>,
    pub glass: Option<Glass>,
}

/// Whether a note of render frame `noted` (and generation) is taken at
/// frame `now`.
fn fresh(noted: (u64, u64), now: (u64, u64)) -> bool {
    noted.1 == now.1 && noted.0 <= now.0 && now.0 - noted.0 < FRESH
}

/// The layers' textures for a dispatch of the render size `render` on
/// `list`, recorded in render frame `frame` of generation `generation`:
/// named on the list as read, their host copies held by it.
pub(crate) fn found(list: &HostList, frame: u64, generation: u64, render: [u32; 2]) -> Found {
    let now = (frame, generation);
    let water = taken(&WATER, now);
    let rays = taken(&WATER_RAYS, now);
    let glass = taken(&GLASS, now);
    let mut held = Vec::new();
    let water = water.and_then(|n| said(water_found(list, &n, rays.as_ref(), render, &mut held), "water"));
    let glass = glass.and_then(|n| said(glass_found(list, &n, render, &mut held), "glass"));
    if !held.is_empty() {
        list.hold(Box::new(held));
    }
    Found { water, glass }
}

/// The note `m` holds if it is taken at `now` ([`fresh`]). One older than
/// that is dropped, and the host copies it holds with it.
fn taken<T: Clone>(m: &Mutex<Option<Noted<T>>>, now: (u64, u64)) -> Option<T> {
    let mut note = lock(m);
    let n = note.as_ref()?;
    let (taken, older) = (fresh((n.frame, n.generation), now), (n.generation, n.frame) < (now.1, now.0));
    if taken {
        return note.as_ref().map(|n| n.of.clone());
    }
    if older {
        *note = None;
    }
    None
}

/// `found`, or why not, said once for each `what`.
fn said<T>(found: Result<T, String>, what: &str) -> Option<T> {
    static WATER_SAID: [AtomicBool; 2] = [const { AtomicBool::new(false) }; 2];
    static GLASS_SAID: [AtomicBool; 2] = [const { AtomicBool::new(false) }; 2];
    let said = if what == "water" { &WATER_SAID } else { &GLASS_SAID };
    match found {
        Ok(found) => {
            if !said[0].swap(true, Relaxed) {
                tracing::info!("Ray Reconstruction: the {what} guides are given where the {what} is in front");
            }
            Some(found)
        }
        Err(why) => {
            if !said[1].swap(true, Relaxed) {
                tracing::info!("Ray Reconstruction: the {what} guides are not given: {why} (said once)");
            }
            None
        }
    }
}

/// The host copy of `tex` if the title's texture is still alive and the
/// same, named on `list` as read by a shader outside the pixel stage, as an
/// upscaler's inputs are, and held into `held`.
fn take(
    list: &HostList,
    tex: &Tex,
    what: &str,
    held: &mut Vec<Arc<HostTexture>>,
) -> Result<(ID3D12Resource, D3D12_RESOURCE_DESC), String> {
    const NON_PIXEL_SHADER_RESOURCE: u32 = 0x40;
    match crate::resource::host_copy_alive(tex.address) {
        Some(copy) if Arc::ptr_eq(&copy, &tex.copy) => {}
        _ => return Err(format!("the {what} was released or replaced")),
    }
    list.uses(tex.address as crate::object::This, &tex.copy, NON_PIXEL_SHADER_RESOURCE);
    held.push(tex.copy.clone());
    // SAFETY: a plain query of a live texture.
    let desc = unsafe { tex.copy.texture.GetDesc() };
    Ok((tex.copy.texture.clone(), desc))
}

fn size(desc: &D3D12_RESOURCE_DESC) -> [u32; 2] {
    [desc.Width as u32, desc.Height]
}

/// Whether a texture of `size` holds the layer's rays for the render size
/// `render`: at most one a pixel.
fn rays_fit(size: [u32; 2], render: [u32; 2]) -> bool {
    size.iter().all(|&n| n > 0) && size[0] <= render[0] && size[1] <= render[1]
}

/// The format a distance texture is read in: `.x` of two half floats.
fn distance_format(format: DXGI_FORMAT) -> Option<DXGI_FORMAT> {
    matches!(format, DXGI_FORMAT_R16G16_FLOAT | DXGI_FORMAT_R16G16_TYPELESS).then_some(DXGI_FORMAT_R16G16_FLOAT)
}

/// Whether a texture of rays' words, of `desc`, goes with distances of
/// `size`.
fn rays_match(desc: &D3D12_RESOURCE_DESC, size: [u32; 2]) -> bool {
    matches!(desc.Format, DXGI_FORMAT_R32_UINT | DXGI_FORMAT_R32_TYPELESS) && self::size(desc) == size
}

fn water_found(
    list: &HostList,
    note: &WaterNote,
    rays: Option<&Tex>,
    render: [u32; 2],
    held: &mut Vec<Arc<HostTexture>>,
) -> Result<Water, String> {
    let (surface, of_surface) = take(list, &note.surface, "water surface", held)?;
    let (depth, of_depth) = take(list, &note.depth, "water's depth", held)?;
    let (distance, of_distance) = take(list, &note.distance, "water rays' distances", held)?;
    if !matches!(of_surface.Format, DXGI_FORMAT_R8G8B8A8_UNORM | DXGI_FORMAT_R8G8B8A8_TYPELESS) {
        return Err(format!("the water surface's format is {}, not RGBA8", of_surface.Format.0));
    }
    let depth_format = super::convert::depth_format(of_depth.Format)
        .ok_or_else(|| format!("the water's depth format is {}", of_depth.Format.0))?;
    if size(&of_surface) != render || size(&of_depth) != render {
        return Err(format!(
            "the water surface is {:?} and its depth {:?}, not the render size {render:?}",
            size(&of_surface),
            size(&of_depth)
        ));
    }
    if distance_format(of_distance.Format).is_none() || !rays_fit(size(&of_distance), render) {
        return Err(format!(
            "the water rays' distances are {:?} of format {}, not RG16F at most the render size",
            size(&of_distance),
            of_distance.Format.0
        ));
    }
    let rays = rays
        .and_then(|r| take(list, r, "water rays' words", held).ok())
        .filter(|(_, d)| rays_match(d, size(&of_distance)))
        .map(|(t, _)| t);
    let bias = note.bias.filter(|b| b.is_finite() && b.abs() <= 1.0).unwrap_or(0.0);
    Ok(Water { surface, depth, depth_format, distance, rays, bias })
}

fn glass_found(list: &HostList, note: &GlassNote, render: [u32; 2], held: &mut Vec<Arc<HostTexture>>) -> Result<Glass, String> {
    let (layer, of_layer) = take(list, &note.layer, "glass layer", held)?;
    let (distance, of_distance) = take(list, &note.distance, "glass rays' distances", held)?;
    if !matches!(of_layer.Format, DXGI_FORMAT_R32G32_UINT | DXGI_FORMAT_R32G32_TYPELESS) || size(&of_layer) != render {
        return Err(format!(
            "the glass layer is {:?} of format {}, not RG32_UINT at the render size {render:?}",
            size(&of_layer),
            of_layer.Format.0
        ));
    }
    if distance_format(of_distance.Format).is_none() || !rays_fit(size(&of_distance), render) {
        return Err(format!(
            "the glass rays' distances are {:?} of format {}, not RG16F at most the render size",
            size(&of_distance),
            of_distance.Format.0
        ));
    }
    let rays = note
        .rays
        .as_ref()
        .and_then(|r| take(list, r, "glass rays' words", held).ok())
        .filter(|(_, d)| rays_match(d, size(&of_distance)))
        .map(|(t, _)| t);
    Ok(Glass { layer, distance, rays })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_note_is_taken_for_its_frame_and_the_one_after_in_its_generation() {
        for (noted, now, taken) in [
            ((10, 2), (10, 2), true),
            ((10, 2), (11, 2), true),
            ((10, 2), (12, 2), false),
            ((10, 2), (9, 2), false),
            ((10, 2), (10, 3), false),
            ((10, 3), (11, 2), false),
        ] {
            assert_eq!(fresh(noted, now), taken, "{noted:?} at {now:?}");
        }
        // A note of a later frame is kept for it; an older one is dropped.
        let note = Mutex::new(Some(Noted { frame: 10, generation: 2, of: 7u32 }));
        assert_eq!(taken(&note, (9, 2)), None);
        assert_eq!(taken(&note, (11, 2)), Some(7));
        assert_eq!(taken(&note, (12, 2)), None);
        assert!(lock(&note).is_none());
    }

    #[test]
    fn the_programs_noted_are_the_two_water_pre_passes_and_the_two_resolves() {
        for hash in WATER_PRE_PASSES.into_iter().chain([WATER_RESOLVE, GLASS_RESOLVE]) {
            assert!(notes(hash), "{hash}");
        }
        // The opaque resolves are the hit distance's (`super::hit`), not these.
        assert!(!notes(super::super::hit::RESOLVE));
        assert!(!notes(super::super::hit::ULTRA_RESOLVE));
        // The raw reflections give the two resolves their word (`super::raw`).
        for hash in [WATER_RESOLVE, GLASS_RESOLVE] {
            assert!(super::super::raw::PROGRAMS.contains(&hash), "{hash}");
        }
    }

    #[test]
    fn the_distances_are_read_at_most_one_a_pixel_with_their_words_beside_them() {
        let render = [3840, 2160];
        assert!(rays_fit(render, render));
        assert!(rays_fit([1920, 1080], render));
        assert!(!rays_fit([3841, 2160], render));
        assert!(!rays_fit([0, 1080], render));
        assert_eq!(distance_format(DXGI_FORMAT_R16G16_TYPELESS), Some(DXGI_FORMAT_R16G16_FLOAT));
        assert_eq!(distance_format(DXGI_FORMAT_R16G16B16A16_FLOAT), None);
        let words = D3D12_RESOURCE_DESC { Format: DXGI_FORMAT_R32_UINT, Width: 1920, Height: 1080, ..Default::default() };
        assert!(rays_match(&words, [1920, 1080]));
        assert!(!rays_match(&words, [3840, 2160]));
        assert!(!rays_match(&D3D12_RESOURCE_DESC { Format: DXGI_FORMAT_R32_FLOAT, ..words }, [1920, 1080]));
    }
}
