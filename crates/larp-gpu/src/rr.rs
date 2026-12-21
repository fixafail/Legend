//! DLSS Ray Reconstruction (NGX feature 13, `nvngx_dlssd.dll`) in place of
//! DLSS Super Resolution, experimental: `LARP_RR=on` (off when unset), which
//! the launcher's switch passes. It is read once at the start, so the game's
//! own menu has no entry for it. Where it cannot run for a frame, DLSS Super
//! Resolution upscales that frame as before ([`crate::dlss`]).
//!
//! Ray Reconstruction wants guides the title's FidelityFX dispatch does not
//! hand over. They come from the title's own G-buffer, found where its
//! targets are set ([`gbuffer`]): six targets and depth, of view formats
//! 29/28/28/28/34/28 (the same layout three independent readings of this
//! build describe: upstream PR 5866, Rick's `dlssrr.rs` and Frontier's
//! guide decode as sov87's patch shows it):
//! - target 0, sRGB diffuse albedo;
//! - target 1, smoothness in red, a 24-bit 12:12 octahedral world normal in
//!   green, blue and alpha;
//! - target 2, specular reflectance stored as `sqrt(1 - sqrt(1 - F0))`.
//!
//! Only the pass that wrote the dispatch's own motion vectors and depth is
//! taken: a pass of the same size that did not (a mirror's, a probe's, an
//! earlier frame's) could be of another camera, so the frame goes to Super
//! Resolution instead.
//!
//! The water and the glass, which the title draws after that pass, are taken
//! from the programs that trace their reflections ([`layers`]): where either
//! is in front, the guides are of its surface.
//!
//! The skin's light, which the title blurs under the skin and adds to the
//! colour after that pass, is given as NVIDIA's subsurface scattering guide:
//! the colour's brightness after those draws less before ([`skin`]).
//!
//! What a reflection shows where it is not in view moves as the ray-tracing
//! instance its ray hit moved, for the specular motion vectors ([`objects`]).
//!
//! A pass of ours ([`convert`]) makes from them, at the render size: linear
//! diffuse albedo, specular albedo ([`SpecularAlbedo`]), world normals with
//! linear roughness in alpha, the specular hit distance ([`hit`]), the
//! specular motion vectors (3.4.8) where it has the hit distance, the motion
//! vectors at the render size and the last frame's camera
//! ([`convert::record`]), with NVIDIA's values for the sky (DLSS-RR guide
//! 3.4.1 to 3.4.9), and, if asked, a responsivity mask (3.4.14). The
//! camera's world-to-view and view-to-clip matrices are frame generation's
//! ([`crate::dlssfg::rr_camera`]). A guide a frame lacks is bound as null:
//! NGX keeps the last value a parameter was given.
//!
//! The colour Ray Reconstruction is given is the title's finished frame, whose
//! ray-traced reflections the title has denoised itself. While Ray
//! Reconstruction takes the frames that is taken out for the pixels that have
//! a ray of their own ([`raw`]), but for the opaque reflections' average over
//! frames and the blur after it, which give them the title's brightness; it
//! has no switch of its own. The sun's shadow stays the title's denoised one.
//!
//! The switches (environment only; they are for testing, and each is to
//! become the default or go, as the test shows):
//! - `LARP_RR`: unset or `off`, Super Resolution as before; `on`, Ray
//!   Reconstruction with the hit distance; `nohit`, without it nor the
//!   specular motion vectors made with it (to tell their part apart).
//! - `LARP_RR_SPECULAR`: the specular albedo guide; `nvidia` (the default),
//!   `envbrdf` or `f0` ([`SpecularAlbedo`]).
//! - `LARP_RR_RESPONSIVITY`: unset or `off`, no responsivity mask (NVIDIA's
//!   default); `on`, the guide pass's mask ([`convert`]).
//! - `LARP_RR_GUIDE_JITTER`: native (default), off or flip. Only affects
//!   the guides. The jitter and matrices sent to NGX stay as they were.
//! - `LARP_RR_PREV_DEPTH`: on by default. Test prior camera depth on
//!   surfaces whose motion agrees with the camera.
//! - `LARP_RR_PHASE`: off by default. Test the game's half-res sample
//!   position against the surface of each pixel.
//! - `LARP_RR_STRICT`: off by default. Require the camera, hit binding
//!   and readable depth and motion in on mode. Still permits nohit tests.
//! - `LARP_RR_FULL_GRID`: on by default. The title traces its reflections at
//!   the screen's resolution at every GI tier, so each pixel's reflection is
//!   its own ray; off, at the tier's own resolution, where only the title's
//!   spatial filters are left out. For tests only: off looks as soft as
//!   without Ray Reconstruction and leaves grain on metal (December 20).
//! - `LARP_RR_AUDIT`: off by default. Sample GPU results on selected frames.

mod alignment;
pub(crate) mod convert;
pub(crate) mod layers;
pub(crate) mod skin;
pub(crate) mod objects;
pub(crate) mod gbuffer;
pub(crate) mod hit;
pub(crate) mod raw;
pub(crate) mod rays;

use std::sync::atomic::{AtomicBool, AtomicU64, Ordering::Relaxed};
use std::sync::{Mutex, OnceLock};

use windows::Win32::Graphics::Direct3D12::ID3D12Resource;

use crate::host::HostList;
use crate::object::This;

/// What `LARP_RR` asks.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Mode {
    /// Super Resolution, as without the switch.
    Off,
    /// Ray Reconstruction with every guide.
    On,
    /// Ray Reconstruction without the specular hit distance.
    NoHit,
}

/// `LARP_RR`'s value: unset or blank is [`Mode::Off`]; anything else not
/// known is refused (the caller says so and keeps it off).
fn parse_mode(value: Option<&str>) -> Result<Mode, String> {
    match value.map(|v| v.trim().to_ascii_lowercase()).as_deref() {
        None | Some("" | "off" | "0") => Ok(Mode::Off),
        Some("on" | "1") => Ok(Mode::On),
        Some("nohit") => Ok(Mode::NoHit),
        Some(other) => Err(other.to_owned()),
    }
}

/// `LARP_RR`, read once.
pub fn mode() -> Mode {
    static MODE: OnceLock<Mode> = OnceLock::new();
    *MODE.get_or_init(|| {
        parse_mode(std::env::var("LARP_RR").ok().as_deref()).unwrap_or_else(|v| {
            tracing::warn!("LARP_RR=\"{v}\" is not off, on or nohit: Ray Reconstruction stays off");
            Mode::Off
        })
    })
}

/// The specular albedo guide (`LARP_RR_SPECULAR`). NVIDIA's guide asks for
/// "the average specular reflectivity given a view direction" (3.4.2), not
/// the material's reflectance at normal incidence.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SpecularAlbedo {
    /// NVIDIA's reference, `EnvBRDFApprox2(F0, roughness^2, NdotV)` (DLSS-RR
    /// guide, appendix): the default.
    Nvidia,
    /// Karis's `EnvBRDFApprox(F0, roughness, NdotV)` (the mobile fit), as
    /// sov87 proposes it for Frontier's guide, to compare against.
    EnvBrdf,
    /// The material's F0 as it is, as Frontier hands it over.
    F0,
}

impl SpecularAlbedo {
    /// Its number in the guide pass's flags ([`convert`]).
    pub(crate) fn code(self) -> u32 {
        match self {
            SpecularAlbedo::F0 => 0,
            SpecularAlbedo::EnvBrdf => 1,
            SpecularAlbedo::Nvidia => 2,
        }
    }

    fn name(self) -> &'static str {
        match self {
            SpecularAlbedo::Nvidia => "nvidia",
            SpecularAlbedo::EnvBrdf => "envbrdf",
            SpecularAlbedo::F0 => "f0",
        }
    }
}

fn parse_specular(value: Option<&str>) -> Result<SpecularAlbedo, String> {
    match value.map(|v| v.trim().to_ascii_lowercase()).as_deref() {
        None | Some("" | "nvidia") => Ok(SpecularAlbedo::Nvidia),
        Some("envbrdf") => Ok(SpecularAlbedo::EnvBrdf),
        Some("f0") => Ok(SpecularAlbedo::F0),
        Some(other) => Err(other.to_owned()),
    }
}

/// `LARP_RR_SPECULAR`, read once.
pub(crate) fn specular() -> SpecularAlbedo {
    static SPECULAR: OnceLock<SpecularAlbedo> = OnceLock::new();
    *SPECULAR.get_or_init(|| {
        parse_specular(std::env::var("LARP_RR_SPECULAR").ok().as_deref()).unwrap_or_else(|v| {
            tracing::warn!("LARP_RR_SPECULAR=\"{v}\" is not nvidia, envbrdf or f0: nvidia is used");
            SpecularAlbedo::Nvidia
        })
    })
}

/// `LARP_RR_RESPONSIVITY`'s value: on or off (unset, blank: off).
fn parse_responsivity(value: Option<&str>) -> Result<bool, String> {
    match value.map(|v| v.trim().to_ascii_lowercase()).as_deref() {
        None | Some("" | "off" | "0") => Ok(false),
        Some("on" | "1") => Ok(true),
        Some(other) => Err(other.to_owned()),
    }
}

/// `LARP_RR_RESPONSIVITY`, read once: whether the guide pass's
/// responsivity mask is handed to Ray Reconstruction (`convert.hlsl`).
pub(crate) fn responsivity() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| {
        parse_responsivity(std::env::var("LARP_RR_RESPONSIVITY").ok().as_deref()).unwrap_or_else(|v| {
            tracing::warn!("LARP_RR_RESPONSIVITY=\"{v}\" is not off or on: off");
            false
        })
    })
}

/// Ray Reconstruction is asked for and NGX has it. Set by [`prepared`]
/// before the title runs.
static ASKED: AtomicBool = AtomicBool::new(false);
/// Given up for the run after [`GIVE_UP_AFTER`] refusals in a row.
static GIVEN_UP: AtomicBool = AtomicBool::new(false);
const GIVE_UP_AFTER: u64 = 30;

/// Whether the upscaler dispatch tries Ray Reconstruction, and so whether
/// the targets and the reflections' resolve are watched ([`gbuffer`],
/// [`hit`]): asked, there, not given up on, and DLSS is the upscaler the
/// title was answered with. Cheap, for the hot paths.
pub(crate) fn watching() -> bool {
    ASKED.load(Relaxed) && !GIVEN_UP.load(Relaxed) && crate::dlss::upscaler() == crate::dlss::DLSS
}

/// `LARP_RR_FULL_GRID` (on unless an off word), read once.
fn full_grid_asked() -> bool {
    static ASKED: OnceLock<bool> = OnceLock::new();
    *ASKED.get_or_init(|| larp_core::switch::on_by_default("LARP_RR_FULL_GRID"))
}

/// Whether the title is to trace its reflections at the screen's resolution at
/// every tier (`larp_hle::q3_guard`, "the full grid"), so that its raw
/// reflections ([`raw`]) are each pixel's own. Asked once, before the title
/// runs and after NGX is prepared: only where Ray Reconstruction is asked for,
/// NGX has it, its library is there and DLSS is the upscaler. Without any of
/// these the title's tables stay as they are. (Legend's own condition; given
/// up on later in the run, the grid stays until the program is started again,
/// with the title's own denoising, as at GI Ultra.)
pub fn full_grid_wanted() -> bool {
    watching() && full_grid_asked()
}

/// NGX is prepared ([`crate::dlss::prepare`]): `available`, whether it has
/// Ray Reconstruction and its library is there, or why not. The line to
/// print, if Ray Reconstruction is asked for.
pub(crate) fn prepared(available: Result<(), String>) -> Option<String> {
    let mode = mode();
    if mode == Mode::Off {
        return None;
    }
    Some(match available {
        Ok(()) => {
            ASKED.store(true, Relaxed);
            format!(
                "Ray Reconstruction asked (LARP_RR={}, LARP_RR_SPECULAR={}, LARP_RR_RESPONSIVITY={}): tried at every \
                 upscaler dispatch, DLSS Super Resolution where it cannot run; jitter phases at least {MIN_PHASES}",
                if mode == Mode::On { "on" } else { "nohit" },
                specular().name(),
                if responsivity() { "on" } else { "off" },
            )
        }
        Err(why) => format!("Ray Reconstruction asked (LARP_RR) but not there: {why}; DLSS Super Resolution runs"),
    })
}

/// The jitter phases NVIDIA asks of Ray Reconstruction at least (DLSS-RR
/// guide 3.6: "at least 32").
const MIN_PHASES: i32 = 32;

/// The jitter phases the title is told to use, of the `count` FidelityFX's
/// rule gives (`crate::dlss::query`): at least [`MIN_PHASES`] when Ray
/// Reconstruction is asked, for the whole run (Super Resolution takes as
/// many as it is given).
pub(crate) fn jitter_phases(count: i32) -> i32 {
    jitter_phases_when(ASKED.load(Relaxed), count)
}

fn jitter_phases_when(asked: bool, count: i32) -> i32 {
    if asked { count.max(MIN_PHASES) } else { count }
}

/// Whether the compute program `hash` is one of those [`word`] gives a word.
pub(crate) fn has_word(hash: &str) -> bool {
    raw::PROGRAMS.contains(&hash) || layers::WATER_PRE_PASSES.contains(&hash)
}

/// The user-data dword and the word a program of [`has_word`] is given at an
/// execution ([`raw`], [`rays`]), where its translation reads it: always 0
/// while Ray Reconstruction does not take the frames.
pub(crate) fn word(hash: &str, user_data: &[larp_shader::emit::UserData]) -> Option<(u32, u32)> {
    raw::word(hash, user_data).or_else(|| rays::word(hash, user_data))
}

// ---------------------------------------------------------------------------
// Frames and generations.

/// Render frames begun ([`frame_begins`]): what a capture and a dispatch of
/// one frame share, whichever thread records which first.
static FRAME: AtomicU64 = AtomicU64::new(0);
/// Bumped wherever what was seen before no longer holds ([`invalidate`]).
static GENERATION: AtomicU64 = AtomicU64::new(0);

/// The title's render thread begins a frame ([`crate::dlss::render_frame_begins`]).
pub(crate) fn frame_begins() {
    FRAME.fetch_add(1, Relaxed);
    if HELD.load(Relaxed) && !watching() {
        release();
    }
}

/// Whether Ray Reconstruction made textures of the render size since the last
/// [`release`] that let all of them go.
static HELD: AtomicBool = AtomicBool::new(false);

/// Ray Reconstruction upscales no more (given up on, or the title was
/// answered with another upscaler): the guides, the hit distance copies, the
/// skin guides and the G-buffer's textures it held go, each once no list
/// that names it is left to run. Asked at every frame until all are gone.
/// What stays, of a few megabytes, is of one size whatever the render size:
/// the markers and the reflected objects' transforms ([`objects`]). (Legend's
/// own; the 8 GB cards' memory is the title's again.)
fn release() {
    gbuffer::forget();
    hit::forget();
    layers::forget();
    skin::forget();
    objects::forget();
    convert::release();
    if hit::release() {
        HELD.store(false, Relaxed);
        tracing::info!("Ray Reconstruction: it upscales no more; its textures are released");
    }
}

/// The render frame being recorded; 0 where the render thread's frame
/// begins are not hooked.
pub(crate) fn frame() -> u64 {
    FRAME.load(Relaxed)
}

pub(crate) fn generation() -> u64 {
    GENERATION.load(Relaxed)
}

/// The title's frame reset, or its upscaler context made or destroyed: sizes
/// and qualities may change from here, so nothing seen before is used again
/// (the G-buffer, the hit distance copies, the guide pass's history).
pub(crate) fn invalidate(why: &str) {
    if !ASKED.load(Relaxed) {
        return;
    }
    let generation = GENERATION.fetch_add(1, Relaxed) + 1;
    gbuffer::forget();
    hit::forget();
    layers::forget();
    skin::forget();
    objects::forget();
    static SAID: AtomicU64 = AtomicU64::new(0);
    if SAID.fetch_add(1, Relaxed) < 16 {
        tracing::info!(generation, "Ray Reconstruction: {why}; the G-buffer and hit distance seen so far are dropped");
    }
}

// ---------------------------------------------------------------------------
// The reflections' resolution.

/// The title's reflections as it runs them now: the active ray-tracing
/// quality tier (0 low to 3 ultra) and that tier's three resolution shifts
/// of the stochastic reflections (0 full resolution, 1 half).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Reflections {
    pub tier: i32,
    pub shifts: [i32; 3],
}

static SEQUENCE_SOURCE: OnceLock<fn() -> Option<u32>> = OnceLock::new();

/// Installed only for a known title build alongside the resolution reader.
pub fn set_sequence_source(source: fn() -> Option<u32>) {
    let _ = SEQUENCE_SOURCE.set(source);
}

/// Carry the full counter plus one. A missing value cannot match phase zero.
fn sequence(shift: u32) -> u32 {
    if shift != 1 || !(alignment::options().phase || alignment::options().audit) {
        return 0;
    }
    SEQUENCE_SOURCE.get().and_then(|read| read()).filter(|&n| n <= 0xffff).map_or(0, |n| n + 1)
}

static REFLECTION_SOURCE: OnceLock<fn() -> Option<Reflections>> = OnceLock::new();

/// Sets what reads the title's reflection quality (`apps/larp`, for the
/// build whose tables are known). Without one the hit distance is not used.
pub fn set_reflection_source(source: fn() -> Option<Reflections>) {
    let _ = REFLECTION_SOURCE.set(source);
}

/// The shift from a pixel to its reflection texel (`pixel >> shift`), from
/// what the title's table says: the tier must be 0 to 3 and its first
/// shift 0 or 1 (the resolve's `s46`, `round(screen width / reflection
/// width)`, is 2 or 1: `crates/larp-shader/src/emit/by_hash/code.rs`).
pub(crate) fn reflection_shift(r: Reflections) -> Result<u32, String> {
    if !(0..=3).contains(&r.tier) {
        return Err(format!("the active reflection tier reads {}, not 0 to 3", r.tier));
    }
    match r.shifts[0] {
        s @ (0 | 1) => Ok(s as u32),
        s => Err(format!("tier {}'s reflection shift reads {s}, not 0 or 1", r.tier)),
    }
}

/// The reflections now, if a source is set and reads them.
pub(crate) fn reflections() -> Result<(Reflections, u32), String> {
    let read = REFLECTION_SOURCE.get().ok_or("this build's reflection tables are not known")?;
    let r = read().ok_or("the reflection tables could not be read")?;
    Ok((r, reflection_shift(r)?))
}

static DIRECT_SOURCE: OnceLock<fn() -> Option<bool>> = OnceLock::new();

/// Sets what reads whether the title's reflections reach the lighting
/// directly, and not through its 2x upscaler of half-resolution reflections
/// (`apps/larp`, for the build whose tables are known). Without one they are
/// taken to go through the upscaler.
pub fn set_direct_source(source: fn() -> Option<bool>) {
    let _ = DIRECT_SOURCE.set(source);
}

/// Whether each pixel's reflection reaches the lighting as a texel of its
/// own: the title resolves the reflections directly and the active tier
/// traces them at the screen's resolution (shift 0). At half resolution, or
/// through the upscaler, a texel stands for a block of 2x2 pixels. False
/// where either cannot be read ([`raw`] then keeps the title's blend). The
/// resolve is read first: it is 1 below Ultra, and the tables are then not
/// read.
pub(crate) fn reflections_per_pixel() -> bool {
    DIRECT_SOURCE.get().and_then(|read| read()) == Some(true) && matches!(reflections(), Ok((_, 0)))
}

// ---------------------------------------------------------------------------
// Counts and what the log says.

// Successful evaluations by CPU binding state. Only the GPU probe can
// say whether the marker matched when the shader actually executed.
static COMPLETE: AtomicU64 = AtomicU64::new(0);
static DEGRADED: AtomicU64 = AtomicU64::new(0);
static DIAGNOSTIC: AtomicU64 = AtomicU64::new(0);
static NO_CAMERA: AtomicU64 = AtomicU64::new(0);
static USED: AtomicU64 = AtomicU64::new(0);
static FELL_BACK: AtomicU64 = AtomicU64::new(0);
/// Evaluations given the guide pass's specular motion vectors.
static SPECULAR_MV: AtomicU64 = AtomicU64::new(0);
static FAILED_IN_A_ROW: AtomicU64 = AtomicU64::new(0);
/// Evaluations whose hit distance was bound: the copy recorded before the
/// dispatch, a copy reserved for it ([`hit`]), none.
pub(crate) static HIT_NOW: AtomicU64 = AtomicU64::new(0);
pub(crate) static HIT_RESERVED: AtomicU64 = AtomicU64::new(0);
pub(crate) static HIT_NONE: AtomicU64 = AtomicU64::new(0);
/// Why the hit distance was last not bound.
static HIT_WHY: Mutex<String> = Mutex::new(String::new());
/// Why the last fall back to Super Resolution was.
static LAST_WHY: Mutex<String> = Mutex::new(String::new());

/// This frame is upscaled by Super Resolution: `why`. Said when the reason
/// changes (at most 64 lines), and counted.
pub(crate) fn fell_back(why: &str) {
    FELL_BACK.fetch_add(1, Relaxed);
    raw::upscaled(false);
    let mut last = LAST_WHY.lock().unwrap_or_else(|e| e.into_inner());
    if *last != why {
        static SAID: AtomicU64 = AtomicU64::new(0);
        if SAID.fetch_add(1, Relaxed) < 64 {
            tracing::info!(
                used = USED.load(Relaxed),
                fell_back = FELL_BACK.load(Relaxed),
                "Ray Reconstruction: {why}; DLSS Super Resolution upscales this frame"
            );
        }
        why.clone_into(&mut last);
    }
}

/// The hit distance is not bound this frame: `why` (said when it changes).
pub(crate) fn hit_off(why: &str) {
    HIT_NONE.fetch_add(1, Relaxed);
    let mut last = HIT_WHY.lock().unwrap_or_else(|e| e.into_inner());
    if *last != why {
        static SAID: AtomicU64 = AtomicU64::new(0);
        if SAID.fetch_add(1, Relaxed) < 64 {
            tracing::info!("Ray Reconstruction: no specular hit distance this frame: {why}");
        }
        why.clone_into(&mut last);
    }
}

/// NGX could not make the Ray Reconstruction feature, or refused its
/// evaluation: counted toward giving up for the run. The reason, for
/// [`fell_back`].
pub(crate) fn refused(what: &str, result: u32) -> String {
    if FAILED_IN_A_ROW.fetch_add(1, Relaxed) + 1 >= GIVE_UP_AFTER && !GIVEN_UP.swap(true, Relaxed) {
        tracing::warn!(
            "Ray Reconstruction: NGX refused it {GIVE_UP_AFTER} times in a row; DLSS Super Resolution for the rest \
             of the run"
        );
    }
    format!("NGX refused {what} ({})", crate::dlss::result_text(result))
}

/// A Ray Reconstruction evaluation was recorded.
pub(crate) fn evaluated(guides: &Guides, render: [u32; 2], output: [u32; 2]) {
    FAILED_IN_A_ROW.store(0, Relaxed);
    raw::upscaled(true);
    let used = USED.fetch_add(1, Relaxed) + 1;
    let (bucket, status) = if mode() == Mode::NoHit {
        (&DIAGNOSTIC, "diagnostic nohit")
    } else if guides.hit.is_some() && guides.camera.is_some() && guides.readable {
        (&COMPLETE, "all inputs bound")
    } else {
        (&DEGRADED, "degraded")
    };
    bucket.fetch_add(1, Relaxed);
    if guides.camera.is_none() {
        NO_CAMERA.fetch_add(1, Relaxed);
    }
    if guides.specular_mv.is_some() {
        SPECULAR_MV.fetch_add(1, Relaxed);
    }
    let was = std::mem::take(&mut *LAST_WHY.lock().unwrap_or_else(|e| e.into_inner()));
    static LAST_STATUS: Mutex<&'static str> = Mutex::new("");
    static CHANGES: AtomicU64 = AtomicU64::new(0);
    let previous = std::mem::replace(&mut *LAST_STATUS.lock().unwrap_or_else(|e| e.into_inner()), status);
    if used == 1 || !was.is_empty() || (previous != status && CHANGES.fetch_add(1, Relaxed) < 32) {
        tracing::info!(
            status,
            valid_depth_motion_jitter = guides.readable,
            render = format_args!("{}x{}", render[0], render[1]),
            output = format_args!("{}x{}", output[0], output[1]),
            specular = guides.specular_mode.name(),
            hit = guides.hit_note.as_str(),
            responsivity = guides.responsivity.is_some(),
            specular_motion = guides.specular_mv.is_some(),
            camera = guides.camera.is_some(),
            "Ray Reconstruction: upscaling{}",
            if used == 1 { " (first frame)" } else { "" }
        );
    }
    summary();
}

/// A line a minute while Ray Reconstruction runs: what happened since the
/// start, by recorded binding state. GPU samples are logged separately.
fn summary() {
    static LAST: Mutex<Option<std::time::Instant>> = Mutex::new(None);
    let mut last = LAST.lock().unwrap_or_else(|e| e.into_inner());
    let now = std::time::Instant::now();
    match *last {
        None => *last = Some(now),
        Some(at) if now.duration_since(at).as_secs() >= 60 => {
            *last = Some(now);
            drop(last);
            tracing::info!(
                used = USED.load(Relaxed),
                fell_back = FELL_BACK.load(Relaxed),
                all_inputs_bound = COMPLETE.load(Relaxed),
                degraded = DEGRADED.load(Relaxed),
                diagnostic_nohit = DIAGNOSTIC.load(Relaxed),
                missing_camera = NO_CAMERA.load(Relaxed),
                specular_motion = SPECULAR_MV.load(Relaxed),
                hit_copied_first = HIT_NOW.load(Relaxed),
                hit_reserved = HIT_RESERVED.load(Relaxed),
                reserved_filled = hit::FILLED.load(Relaxed),
                reserved_never_filled = hit::FAILED.load(Relaxed),
                hit_not_bound = HIT_NONE.load(Relaxed),
                captures = hit::CAPTURED.load(Relaxed),
                captures_unused = hit::UNUSED.load(Relaxed),
                reflections_raw = raw::RAW.load(Relaxed),
                reflections_filtered = raw::FILTERED.load(Relaxed),
                reflections_without_rule = raw::UNREAD.load(Relaxed),
                skin_guides_refused_all_held = skin::REFUSED.load(Relaxed),
                skin_guides_grown = skin::GROWN.load(Relaxed),
                "Ray Reconstruction: since the start"
            );
        }
        Some(_) => {}
    }
}

// ---------------------------------------------------------------------------
// The guides of one upscaler dispatch.

/// What the upscaler dispatch hands over that the guides need.
pub(crate) struct Asked {
    pub render: [u32; 2],
    pub upscale: [u32; 2],
    pub hdr: bool,
    /// The dispatch's depth and motion vectors (title objects).
    pub depth: This,
    pub vectors: This,
    /// The motion vectors' scale to pixels, and whether they are at the
    /// output's size (else the render size's).
    pub vectors_scale: [f32; 2],
    pub vectors_at_output: bool,
    pub vectors_jittered: bool,
    pub native_jitter: [f32; 2],
    pub context: usize,
    pub planes: [f32; 2],
    pub fov: f32,
    pub depth_inverted: bool,
    /// The title asks for the history to be dropped (a cut).
    pub reset: bool,
}

/// The guides one evaluation binds; whatever is `None` is bound as null.
pub(crate) struct Guides {
    pub albedo: ID3D12Resource,
    pub specular: ID3D12Resource,
    /// World normals, linear roughness in alpha (packed roughness).
    pub normals: ID3D12Resource,
    pub hit: Option<ID3D12Resource>,
    pub responsivity: Option<ID3D12Resource>,
    /// The specular motion vectors, where the guide pass made them
    /// ([`convert::record`]).
    pub specular_mv: Option<ID3D12Resource>,
    /// The skin light's change, where the frame drew it ([`skin`]).
    pub skin: Option<ID3D12Resource>,
    pub camera: Option<crate::dlssfg::RrCamera>,
    pub specular_mode: SpecularAlbedo,
    /// For the log: how the hit distance stands.
    pub hit_note: String,
    pub readable: bool,
}

/// Records the guide pass on `list` for this dispatch; Err: why Ray
/// Reconstruction cannot run this frame (Super Resolution does).
pub(crate) fn gather(list: &HostList, asked: &Asked) -> Result<Guides, String> {
    if asked.render.contains(&0) || asked.upscale.contains(&0) {
        return Err("empty render or output size".to_owned());
    }
    if !asked.hdr {
        return Err("the title's colour is not HDR".to_owned());
    }
    let frame = frame();
    let generation = generation();
    let seen = gbuffer::for_dispatch(frame, generation, asked.render, asked.vectors as usize, asked.depth as usize)?;
    let (albedo, normals, reflectance) = seen.readable(list)?;
    let depth = crate::dlss::input_resource(list, asked.depth);
    let vectors = crate::dlss::input_resource(list, asked.vectors);
    let camera = crate::dlssfg::rr_camera(asked.planes, asked.fov, asked.depth_inverted);
    let opts = alignment::options();
    let strict = opts.strict && mode() == Mode::On;
    let mut specular_mode = specular();
    if camera.is_none() && specular_mode != SpecularAlbedo::F0 {
        static SAID: AtomicBool = AtomicBool::new(false);
        if !SAID.swap(true, Relaxed) {
            tracing::info!(
                "Ray Reconstruction: no camera that fits the dispatch; the specular albedo guide is F0 on such \
                 frames (said once)"
            );
        }
        specular_mode = SpecularAlbedo::F0;
    }
    // The hit distance, if it can be bound: its shift now (the tier changes
    // only at a reset, which starts a new generation).
    let hit_plan = match (mode(), camera.as_ref()) {
        (Mode::NoHit, _) => Err("LARP_RR=nohit".to_owned()),
        (_, None) => Err("no camera matrices for it".to_owned()),
        _ if frame == 0 => Err("the render thread's frame begins are not hooked".to_owned()),
        _ => reflections().map(|(_, shift)| shift),
    };
    let sequence = hit_plan.as_ref().map_or(0, |&shift| self::sequence(shift));
    HELD.store(true, Relaxed);
    let views = convert::views()?;
    let outputs = convert::outputs(asked.render)?;
    let bound = hit_plan.and_then(|shift| {
        let named = [asked.depth as usize, asked.vectors as usize];
        hit::bind(frame, generation, named, &seen, asked.render, shift)
            .map(|(bound, note)| (bound, shift, note))
    });
    let (bound, hit_note) = match bound {
        Ok((bound, shift, note)) => (Some((bound, shift)), note),
        Err(why) => {
            hit_off(&why);
            if strict {
                return Err(format!("RR strict mode requires a hit-distance binding ({why})"));
            }
            (None, format!("off ({why})"))
        }
    };
    // The mask needs the camera to tell surfaces apart (`convert.hlsl`).
    let respond = responsivity() && camera.is_some();
    // The water and the glass where they are in front of the G-buffer's
    // surfaces (`layers`).
    let layers = layers::found(list, frame, generation, asked.render);
    let skin = skin::take(list, asked.render, frame, generation);
    if frame != self::frame() || generation != self::generation() {
        return Err("frame or context changed during guide lookup".to_owned());
    }
    let sample = alignment::Sample {
        view: alignment::View {
            context: asked.context,
            targets: seen.identity(),
            output: asked.upscale,
            at_output: asked.vectors_at_output,
            jittered: asked.vectors_jittered,
            inverted: asked.depth_inverted,
            shift: bound.as_ref().map(|(_, shift)| *shift),
        },
        native: asked.native_jitter,
    };
    let recorded = convert::record(
        list,
        &views,
        &outputs,
        &convert::Inputs {
            albedo,
            normals,
            specular: reflectance,
            depth: depth.map(|d| (d, asked.depth_inverted)),
            vectors: vectors.map(|v| convert::Vectors { texture: v, scale: asked.vectors_scale, at_output: asked.vectors_at_output }),
            hit: bound.as_ref().map(|(b, shift)| convert::HitCopy {
                texture: &b.slot.texture,
                index: b.slot.index,
                ticket: b.ticket,
                shift: *shift,
                format: b.slot.shape.format,
                mirror: b.kind == hit::Kind::MirrorDepth,
            }),
            layers: &layers,
        },
        &convert::Settings {
            render: asked.render,
            upscale: asked.upscale,
            specular: specular_mode,
            sample,
            sequence,
            strict,
            camera,
            frame,
            generation,
            reset: asked.reset,
            responsivity: respond,
        },
    )?;
    seen.hold(list);
    list.hold(Box::new(views));
    list.hold(Box::new(outputs.clone()));
    let hit = bound.map(|(bound, _)| {
        list.hold(Box::new(bound));
        outputs.hit.clone()
    });
    Ok(Guides {
        albedo: outputs.albedo.clone(),
        specular: outputs.specular.clone(),
        normals: outputs.normals.clone(),
        hit,
        responsivity: respond.then(|| outputs.responsivity.clone()),
        specular_mv: recorded.specular_mv.then(|| outputs.specular_mv.clone()),
        skin,
        camera,
        specular_mode,
        readable: recorded.readable,
        hit_note,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rr_is_off_unless_asked_on_or_nohit() {
        for off in [None, Some(""), Some(" "), Some("off"), Some("OFF"), Some("0")] {
            assert_eq!(parse_mode(off), Ok(Mode::Off), "{off:?}");
        }
        assert_eq!(parse_mode(Some("on")), Ok(Mode::On));
        assert_eq!(parse_mode(Some(" On \r\n")), Ok(Mode::On));
        assert_eq!(parse_mode(Some("1")), Ok(Mode::On));
        assert_eq!(parse_mode(Some("nohit")), Ok(Mode::NoHit));
        assert_eq!(parse_mode(Some("NoHit")), Ok(Mode::NoHit));
        assert_eq!(parse_mode(Some("yes")), Err("yes".to_owned()));
        assert_eq!(parse_mode(Some("raw")), Err("raw".to_owned()));
    }

    #[test]
    fn the_specular_guide_is_nvidias_unless_asked_otherwise() {
        for default in [None, Some(""), Some("nvidia"), Some(" NVIDIA ")] {
            assert_eq!(parse_specular(default), Ok(SpecularAlbedo::Nvidia), "{default:?}");
        }
        assert_eq!(parse_specular(Some("envbrdf")), Ok(SpecularAlbedo::EnvBrdf));
        assert_eq!(parse_specular(Some("F0")), Ok(SpecularAlbedo::F0));
        assert_eq!(parse_specular(Some("karis")), Err("karis".to_owned()));
        // The pass's numbers are fixed (`convert.hlsl`).
        assert_eq!(
            [SpecularAlbedo::F0, SpecularAlbedo::EnvBrdf, SpecularAlbedo::Nvidia].map(SpecularAlbedo::code),
            [0, 1, 2]
        );
    }

    #[test]
    fn the_responsivity_mask_is_off_unless_asked_on() {
        for off in [None, Some(""), Some("off"), Some(" OFF "), Some("0")] {
            assert_eq!(parse_responsivity(off), Ok(false), "{off:?}");
        }
        assert_eq!(parse_responsivity(Some("on")), Ok(true));
        assert_eq!(parse_responsivity(Some("1")), Ok(true));
        assert_eq!(parse_responsivity(Some("max")), Err("max".to_owned()));
    }

    #[test]
    fn ray_reconstruction_asks_32_jitter_phases_at_least_and_nothing_changes_without_it() {
        // FidelityFX's rule, 8 times the ratio of areas: Ultra Quality at
        // 3440x1440 gives 13.
        assert_eq!(jitter_phases_when(true, 13), 32);
        assert_eq!(jitter_phases_when(true, 72), 72, "Ultra Performance's own count is kept");
        assert_eq!(jitter_phases_when(false, 13), 13);
    }

    #[test]
    fn only_the_thirteen_programs_have_a_word() {
        let all = raw::PROGRAMS.iter().chain(&layers::WATER_PRE_PASSES);
        assert_eq!(all.clone().collect::<std::collections::HashSet<_>>().len(), 13);
        assert!(all.clone().all(|hash| has_word(hash)));
        for other in ["34992f2b65a789a5", "9a33a94e28209a2f", ""] {
            assert!(!has_word(other), "{other}");
        }
    }

    #[test]
    fn the_shift_is_the_active_tiers_and_nothing_else_is_believed() {
        let at = |tier, shift| Reflections { tier, shifts: [shift; 3] };
        // Q0 to Q2 trace at half resolution, Q3 at full (sov87's table).
        for tier in 0..=2 {
            assert_eq!(reflection_shift(at(tier, 1)), Ok(1));
        }
        assert_eq!(reflection_shift(at(3, 0)), Ok(0));
        assert!(reflection_shift(at(4, 0)).is_err());
        assert!(reflection_shift(at(-1, 1)).is_err());
        assert!(reflection_shift(at(3, 2)).is_err());
        assert!(reflection_shift(at(1, -1)).is_err());
    }
}
