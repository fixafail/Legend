// Adapted from fixafail/Razor 9a53a31, 4684b4b and skuza-oss/vodka (GPL-3.0-or-later). See CREDITS.md.
//! NVIDIA DLSS or AMD FSR in place of the title's FidelityFX upscaler
//! (on by default; `LARP_UPSCALER=off` leaves the title as it is).
//!
//! The title calls FidelityFX through four imports of
//! `amd_fidelityfx_loader_xbox.dll`; `apps/larp` puts [`create_context`],
//! [`destroy_context`], [`query`] and [`dispatch`] in their slots, so the
//! console's FidelityFX code never runs. The descriptions are FidelityFX's
//! public API (`ffx_api.h`, `ffx_upscale.h`): a context is an object of
//! ours, made for DLSS or for FSR ([`crate::fsr`]) as the upscaler taken
//! when the title makes it. On a DLSS context the jitter queries are
//! answered as FSR answers them, and a dispatch is a DLSS evaluation
//! recorded into the title's host list where the dispatch stands; on an
//! FSR context both are AMD's runtime's. The title picks the FidelityFX path
//! only on a Series S; `apps/larp` detours its pick, after [`prepare`]
//! or [`crate::fsr::prepare`] said one of the two is ready.
//!
//! DittoSR ([`DITTO`]) is a third answer, on the FSR path with its own
//! FidelityFX runtime ([`crate::ffx::Library::Ditto`]).
//!
//! Which upscaler answers (the title's own, DLSS or FSR), and at what part
//! of the output size the title renders for DLSS or FSR, is asked for at any
//! time ([`ask_upscaler`], [`ask_scale`]: the layer's settings) and taken up
//! where the title takes up its own
//! settings: at its start and at its frame reset, which makes the
//! render-size targets, the upscaler and its context again from sizes it
//! asks for anew: every reset
//! destroys the title's FidelityFX context and makes it again (its callback
//! 18, "FidelityFX upscaler (FSR)"), so a change between DLSS and FSR is
//! a context of the other kind. The reset's
//! callback that sets those sizes is detoured ([`resetting`]) and what is
//! asked is taken there, so every size the reset reads is the new one and
//! none read before it is; outside a reset the title is answered as it was
//! at the last. A change asks the title for the reset by the request its
//! own settings raise, on the title's render thread as it begins a frame
//! ([`render_frame_begins`]). The thread matters: the render thread tests
//! the request twice at a frame's end, before and after it lets the update
//! thread go on. A reset found at the first test runs while the update
//! thread waits; one found only at the second runs while the update thread
//! builds the next frame, which is then recorded with pointers the reset
//! freed (the cascade shadows' shader instance, for one). Raised on the
//! render thread at its frame's begin, the request is there at the first test.
//!
//! NGX is called by function pointer from the driver's core library
//! (`_nvngx.dll`), not linked: nothing of NVIDIA's is part of this program.
//! Its parameter maps are a C++ interface, called through its table of
//! virtual functions, whose layout is checked at start ([`Layout`]).

use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, AtomicUsize, Ordering::{AcqRel, Acquire, Relaxed, Release}};
use std::sync::{Arc, Mutex, OnceLock, Weak};

use windows::Win32::Graphics::Direct3D12::ID3D12Resource;
use windows::core::Interface;

use crate::object::This;

/// The title's upscaler is answered by DLSS or FSR where the host has one
/// (checked when the title loads; with neither, the title keeps its own).
/// `LARP_UPSCALER=off` (or `0`, its number) leaves the title's own, unhooked.
pub fn wanted() -> bool {
    static ON: OnceLock<bool> = OnceLock::new();
    *ON.get_or_init(|| wanted_for(std::env::var("LARP_UPSCALER").ok().as_deref()))
}

/// [`wanted`] for the variable's value: every value but `off` or `0`, the
/// settings' off by its text or its number (`larp_hle::settings`).
fn wanted_for(value: Option<&str>) -> bool {
    value.is_none_or(|v| {
        let v = v.trim();
        !(v.eq_ignore_ascii_case("off") || v == "0")
    })
}

#[cfg(test)]
mod wanted_tests {
    use super::wanted_for;

    #[test]
    fn upscaler_off_by_text_or_number_is_unhooked() {
        assert!(wanted_for(None));
        for off in ["off", " OFF ", "0", " 0 "] {
            assert!(!wanted_for(Some(off)), "{off:?}");
        }
        for on in ["dlss", "fsr", "dittosr", "1", "2", "3", ""] {
            assert!(wanted_for(Some(on)), "{on:?}");
        }
    }
}

/// The upscalers: the title's own (TAA2), DLSS, FSR.
pub const OWN: u32 = 0;
pub const DLSS: u32 = 1;
pub const FSR: u32 = 2;
pub const DITTO: u32 = 3;
/// Asked for: the default ([`ask_upscaler`]).
const DEFAULT: u32 = u32::MAX;

/// Match the title's two-thirds input when no upscaler mode was chosen.
/// The initial request and a reset to default must agree.
pub const DEFAULT_SCALE: f64 = 2.0 / 3.0;

/// What is asked for: the upscaler, and the render size as a part of the
/// output size (an `f32`'s bits).
static ASKED_UPSCALER: AtomicU32 = AtomicU32::new(DEFAULT);
static ASKED_SCALE: AtomicU32 = AtomicU32::new((DEFAULT_SCALE as f32).to_bits());

/// What the title is answered with: the scale's bits, the upscaler above
/// them ([`UPSCALER_SHIFT`]); nothing until the title first asks.
static TAKEN: AtomicU64 = AtomicU64::new(NOT_TAKEN);
const NOT_TAKEN: u64 = u64::MAX;
const UPSCALER_SHIFT: u32 = 32;

/// Why DLSS and FSR, by their number less one, cannot answer in this run.
static MISSING: [OnceLock<String>; 3] = [const { OnceLock::new() }; 3];

/// The title's request for its frame reset (`g_frame_reset_request`, a
/// byte), as an address; 0 where the reset is not hooked, and what is asked
/// later than the start is then for the next start.
static RESET_REQUEST: AtomicUsize = AtomicUsize::new(0);

/// The title's render thread tells its frames' begins
/// ([`render_frame_begins`]); without them the request is not raised.
static RENDER_THREAD: AtomicBool = AtomicBool::new(false);

/// Why neither DLSS nor FSR answers in this run, where neither can.
static NOT_USED: OnceLock<String> = OnceLock::new();

/// Both sides of the title's render size are multiples of this: it makes
/// targets of a half, a quarter and a sixteenth of the size rounding down
/// and counts the 16-pixel tiles they hold rounding up.
const GRID: i32 = 16;

/// Whether `upscaler` can answer in this run.
fn ready(upscaler: u32) -> bool {
    match upscaler {
        DLSS => NGX.get().is_some(),
        FSR => crate::fsr::ready(crate::ffx::Library::Amd),
        DITTO => crate::fsr::ready(crate::ffx::Library::Ditto),
        _ => true,
    }
}

fn name(upscaler: u32) -> &'static str {
    match upscaler {
        DLSS => "DLSS",
        FSR => "FSR",
        DITTO => "DittoSR",
        _ => "the title's own",
    }
}

/// The upscaler of what is asked or taken.
fn upscaler_of(taken: u64) -> u32 {
    (taken >> UPSCALER_SHIFT) as u32
}

/// The upscaler asked for, as it can answer: the default is DLSS where it
/// is ready, else FSR where it is, else the title's own; one asked that is
/// not ready leaves the title's own ([`status`] says why).
fn asked_upscaler() -> u32 {
    match ASKED_UPSCALER.load(Relaxed) {
        DEFAULT => [DLSS, FSR].into_iter().find(|&u| ready(u)).unwrap_or(OWN),
        u if ready(u) => u,
        _ => OWN,
    }
}

fn asked_for() -> u64 {
    u64::from(ASKED_SCALE.load(Relaxed)) | u64::from(asked_upscaler()) << UPSCALER_SHIFT
}

/// Asks for an upscaler: [`OWN`], [`DLSS`] or [`FSR`]; `None` (or any other
/// number) for the default. From any thread, taken at the title's frame
/// reset (module comment).
pub fn ask_upscaler(which: Option<u32>) {
    let which = which.filter(|w| matches!(*w, OWN | DLSS | FSR | DITTO)).unwrap_or(DEFAULT);
    ASKED_UPSCALER.store(which, Relaxed);
}

/// `upscaler` ([`DLSS`] or [`FSR`]) cannot answer in this run: why, for
/// [`status`].
pub fn missing(upscaler: u32, why: &str) {
    if let Some(slot) = upscaler.checked_sub(1).and_then(|i| MISSING.get(i as usize)) {
        let _ = slot.set(why.to_owned());
    }
}

/// Why `upscaler` cannot answer in this run, where [`missing`] was told.
pub(crate) fn why_missing(upscaler: u32) -> Option<&'static str> {
    MISSING.get(upscaler.checked_sub(1)? as usize)?.get().map(String::as_str)
}

/// Asks for a render size of `scale` of the output size (to the title's
/// grid: [`render_size`]); from any thread, taken at the title's frame
/// reset.
pub fn ask_scale(scale: f64) {
    ASKED_SCALE.store((scale as f32).to_bits(), Relaxed);
}

/// The title's frame reset is hooked ([`resetting`] is called from it) and
/// its request is the byte at `request`.
pub fn reset_hooked(request: usize) {
    RESET_REQUEST.store(request, Relaxed);
}

/// The begin of the render thread's frames is hooked
/// ([`render_frame_begins`] is called from it).
pub fn render_thread_hooked() {
    RENDER_THREAD.store(true, Relaxed);
}

/// Neither DLSS nor FSR can answer in this run: why, for [`status`].
pub fn not_used(why: &str) {
    let _ = NOT_USED.set(why.to_owned());
}

/// What is asked for is taken while the title runs.
pub fn live() -> bool {
    NOT_USED.get().is_none() && RESET_REQUEST.load(Relaxed) != 0 && RENDER_THREAD.load(Relaxed)
}

fn unavailable(asked: u32, why: &str, missing: &[OnceLock<String>]) -> String {
    let base = larp_core::i18n::format("status.not_there", &[&why]);
    let detail = asked
        .checked_sub(1)
        .and_then(|i| missing.get(i as usize))
        .and_then(OnceLock::get);
    match detail {
        Some(error) => format!("{base} {}: {error}.", name(asked)),
        None => base,
    }
}

/// For the settings menu: how the upscaler stands against what was asked
/// for: which answers (and FSR's version), why one asked is not there, or
/// when what is asked is taken; empty with nothing to say.
pub fn status() -> String {
    if let Some(why) = NOT_USED.get() {
        return unavailable(ASKED_UPSCALER.load(Relaxed), why, &MISSING);
    }
    let mut said = Vec::new();
    let asked = ASKED_UPSCALER.load(Relaxed);
    if matches!(asked, DLSS | FSR | DITTO) && !ready(asked) {
        let why = MISSING[asked as usize - 1]
            .get()
            .map(String::as_str)
            .unwrap_or_else(|| larp_core::i18n::text("status.not_readied"));
        said.push(larp_core::i18n::format("status.upscaler_missing", &[&name(asked), &why]));
    }
    match TAKEN.load(Relaxed) {
        taken if taken != NOT_TAKEN && taken != asked_for() => {
            let key = if live() { "status.waits_frame_reset" } else { "status.taken_next_start" };
            said.push(larp_core::i18n::text(key).to_owned());
        }
        taken => match upscaler_of(if taken == NOT_TAKEN { asked_for() } else { taken }) {
            DLSS => said.push(larp_core::i18n::text("status.dlss_answers").to_owned()),
            DITTO => said.push(match crate::fsr::version(crate::ffx::Library::Ditto) {
                Some(v) => larp_core::i18n::format("status.ditto_version_answers", &[&v]),
                None => larp_core::i18n::text("status.ditto_answers").to_owned(),
            }),
            FSR => said.push(match crate::fsr::version(crate::ffx::Library::Amd) {
                Some(v) => larp_core::i18n::format("status.fsr_version_answers", &[&v]),
                None => larp_core::i18n::text("status.fsr_answers").to_owned(),
            }),
            _ => {}
        },
    }
    said.join(" ")
}

/// What the title is answered with: at its first question what is asked,
/// from then on what its last frame reset took ([`resetting`]).
fn taken() -> u64 {
    let asked = asked_for();
    match TAKEN.compare_exchange(NOT_TAKEN, asked, Relaxed, Relaxed) {
        Ok(_) => asked,
        Err(taken) => taken,
    }
}

/// The title's render thread begins a frame: while what is asked is not
/// what the title was answered with, its request for the frame reset is
/// raised, here and on this thread so that the frame's end finds it at its
/// first test (module comment), and at every frame until the reset has
/// taken it.
pub fn render_frame_begins() {
    crate::rr::frame_begins();
    let request = RESET_REQUEST.load(Relaxed);
    let taken = TAKEN.load(Relaxed);
    if request != 0 && taken != NOT_TAKEN && taken != asked_for() {
        // SAFETY: the title's global in its mapped image, a byte its own
        // code sets to 1 (`frame_reset_request`) and reads on its update
        // and render threads.
        unsafe { (request as *mut u8).write_volatile(1) };
    }
}

/// The upscaler that answers as the title was last told, or as asked
/// before it was told anything (for the settings menu): [`OWN`], [`DLSS`]
/// or [`FSR`].
pub(crate) fn upscaler() -> u32 {
    upscaler_of(match TAKEN.load(Relaxed) {
        NOT_TAKEN => asked_for(),
        taken => taken,
    })
}

/// DLSS or FSR answers as the title was last told, or as asked before it
/// was told anything (for the settings menu).
pub(crate) fn on() -> bool {
    upscaler() != OWN
}

/// The title's frame reset is about to set its output and render size, the
/// first thing it makes again: what is asked is taken from here on.
pub fn resetting() {
    crate::slotfree::frame_reset();
    crate::rr::invalidate("the title's frame reset");
    let asked = asked_for();
    let was = TAKEN.swap(asked, Relaxed);
    if was != asked {
        tracing::info!(
            upscaler = name(upscaler_of(asked)),
            scale = f32::from_bits(asked as u32),
            "upscaler: the settings' choice taken at the title's frame reset"
        );
    }
}

/// DLSS or FSR answers in place of the title's own upscaler (for the
/// detour of its pick): the layer answers the title's FidelityFX path.
pub fn answers() -> bool {
    wanted() && NOT_USED.get().is_none() && upscaler_of(taken()) != OWN
}

/// The render size on the path DLSS or FSR answers for an output of `width` x
/// `height`: each side the scale taken of the output's, to the nearest
/// line of the title's grid ([`GRID`]) that is not past the output's.
pub fn render_size(width: i32, height: i32) -> (i32, i32) {
    let scale = f64::from(f32::from_bits(taken() as u32));
    let side = |output: i32| {
        let lines = (f64::from(output) * scale / f64::from(GRID) + 0.5).floor() as i32;
        lines.min(output / GRID).max(1) * GRID
    };
    (side(width), side(height))
}

/// One side of the render size the title's own upscaler asks for (two thirds of the output's,
/// cut off), on the title's grid ([`GRID`]): the next line at or above it, never past the
/// output's, never below what the title asked. 3840x2160 and 1920x1080 give multiples of the grid
/// as they are; 2560 gives 1706, whose last 10 columns have no place in the water's mask of a
/// sixteenth of the size: at GI Ultra coloured points flicker there at the right edge.
pub fn own_side(asked: i32, output: i32) -> i32 {
    let up = asked.saturating_add(GRID - 1) / GRID * GRID;
    up.min(output).max(asked)
}

// FidelityFX API constants (`ffx_api.h`, `ffx_upscale.h`).
const FFX_OK: u32 = 0;
const FFX_ERROR: u32 = 1;
const FFX_UNKNOWN_DESCTYPE: u32 = 2;
const FFX_PARAMETER: u32 = 6;
const CREATE_UPSCALE: u64 = 0x0001_0000;
const DISPATCH_UPSCALE: u64 = 0x0001_0001;
const QUERY_PHASE_COUNT: u64 = 0x0001_0004;
const QUERY_JITTER_OFFSET: u64 = 0x0001_0005;
const QUERY_GPU_MEMORY: u64 = 0x0001_0008;
/// `FFX_UPSCALE_ENABLE_*` create flags.
const FFX_HDR: u32 = 1 << 0;
const FFX_DISPLAY_RESOLUTION_MV: u32 = 1 << 1;
const FFX_MV_JITTERED: u32 = 1 << 2;
const FFX_DEPTH_INVERTED: u32 = 1 << 3;
const FFX_AUTO_EXPOSURE: u32 = 1 << 5;

// NGX constants (`nvsdk_ngx_defs.h`).
const NGX_VERSION_API: u32 = 0x15;
const NGX_ENGINE_CUSTOM: i32 = 0;
const NGX_FEATURE_SUPER_SAMPLING: i32 = 1;
/// `NVSDK_NGX_Feature_RayReconstruction` (`nvsdk_ngx_defs.h`).
const NGX_FEATURE_RAY_RECONSTRUCTION: i32 = 13;
/// `NVSDK_NGX_DLSS_Denoise_Mode_DLUnified`, `NVSDK_NGX_DLSS_Roughness_Mode_Packed`
/// (`nvsdk_ngx_defs_dlssd.h`).
const RR_DENOISE_UNIFIED: i32 = 1;
const RR_ROUGHNESS_PACKED: u32 = 1;
/// Ray Reconstruction's preset F, "Default model RR2" (`nvsdk_ngx_defs_dlssd.h`;
/// G and later revert to the default).
const RR_PRESET_F: u32 = 6;
const DLSS_IS_HDR: i32 = 1 << 0;
const DLSS_MV_LOW_RES: i32 = 1 << 1;
const DLSS_MV_JITTERED: i32 = 1 << 2;
const DLSS_DEPTH_INVERTED: i32 = 1 << 3;
const DLSS_AUTO_EXPOSURE: i32 = 1 << 6;
/// `NVSDK_NGX_DLSS_Hint_Render_Preset_Default` (0): lets `nvngx_dlss.dll` pick
/// NVIDIA's per-mode official default (DLSS 310.5+: Preset K for DLAA/Quality/
/// Balanced, Preset M for Performance, Preset L for Ultra Performance) without
/// forcing the heavier 2nd-gen Transformer model onto DLAA/Quality or older DLLs.
const PRESET_DEFAULT: u32 = 0;

/// Unified NGX / Streamline project identifier (GUID form, engine "custom")
/// shared between `crate::dlss` and `crate::slfg` so both initialize NGX with
/// the same project identity.
pub(crate) const PROJECT_ID: &std::ffi::CStr = c"6e0c1f52-5b0a-4c1e-9d63-2f1a7c9b4d10";

/// `NVSDK_NGX_SUCCEED`.
pub(crate) fn succeeded(result: u32) -> bool {
    result & 0xFFF0_0000 != 0xBAD0_0000
}

/// What NGX's header says of a failure.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct ResultName {
    /// The header's name for it, without the `NVSDK_NGX_Result_` or
    /// `NVSDK_NGX_Result_FAIL_` before it.
    pub name: &'static str,
    /// The header's comment on it, in short.
    pub meaning: &'static str,
}

/// The name and meaning NGX's header gives a failure (`NVSDK_NGX_Result`).
/// None: a success, or a failure the header has no name for.
///
/// From `include/nvsdk_ngx_defs.h` of NVIDIA/DLSS (commit 9981c63), lines
/// 96 to 178; each arm names the line of its value.
pub(crate) fn result_name(result: u32) -> Option<ResultName> {
    let (name, meaning) = match result {
        // Line 102.
        0xBAD0_0000 => ("Fail", "a failure of no named kind"),
        // Line 106.
        0xBAD0_0001 => (
            "FeatureNotSupported",
            "not supported by this system, card or graphics API",
        ),
        // Line 113.
        0xBAD0_0002 => (
            "PlatformError",
            "an error in the graphics API, the operating system or a library NGX uses, such as NvAPI",
        ),
        // Line 118.
        0xBAD0_0003 => (
            "FeatureAlreadyExists",
            "a feature with the same parameters exists already",
        ),
        // Line 121.
        0xBAD0_0004 => ("FeatureNotFound", "no feature of this handle was found"),
        // Line 125.
        0xBAD0_0005 => (
            "InvalidParameter",
            "a parameter had the wrong value or type, or a required one was missing",
        ),
        // Line 130.
        0xBAD0_0006 => (
            "ScratchBufferTooSmall",
            "a scratch buffer was needed, and none or too small a one was given",
        ),
        // Line 134.
        0xBAD0_0007 => ("NotInitialized", "NGX was not initialised"),
        // Line 138.
        0xBAD0_0008 => (
            "UnsupportedInputFormat",
            "an input buffer has a format that is not supported",
        ),
        // Line 143.
        0xBAD0_0009 => (
            "RWFlagMissing",
            "an output buffer does not allow unordered access",
        ),
        // Line 146.
        0xBAD0_000A => ("MissingInput", "a required input was not given"),
        // Line 150.
        0xBAD0_000B => (
            "UnableToInitializeFeature",
            "the feature could not be initialised, likely because its library was not found",
        ),
        // Line 154.
        0xBAD0_000C => ("OutOfDate", "a newer driver or feature library is needed"),
        // Line 158.
        0xBAD0_000D => ("OutOfGPUMemory", "not enough GPU memory"),
        // Line 161.
        0xBAD0_000E => (
            "UnsupportedFormat",
            "a buffer has a format that is not supported",
        ),
        // Line 165.
        0xBAD0_000F => (
            "UnableToWriteToAppDataPath",
            "NGX has no permission to write to its data folder",
        ),
        // Line 169.
        0xBAD0_0010 => (
            "UnsupportedParameter",
            "a parameter or its value is not supported by this version",
        ),
        // Line 173.
        0xBAD0_0011 => (
            "Denied",
            "NVIDIA has restricted the feature for this application",
        ),
        // Line 177.
        0xBAD0_0012 => (
            "NotImplemented",
            "not implemented in this version of NGX, the driver or the feature library",
        ),
        _ => return None,
    };
    Some(ResultName { name, meaning })
}

/// A result code as a message shows it: the number, and where the header
/// names it ([`result_name`]) the name and meaning, as in
/// `0xbad00005 (InvalidParameter: a parameter had the wrong value ...)`.
pub(crate) fn result_text(result: u32) -> String {
    match result_name(result) {
        Some(ResultName { name, meaning }) => format!("{result:#x} ({name}: {meaning})"),
        None => format!("{result:#x}"),
    }
}

/// A feature's `FeatureInitResult` capability parameter as a message shows
/// it: a result code ([`result_text`]) NGX gives as a signed integer, or
/// that NGX gave none.
pub(crate) fn init_result_text(init_result: Option<i32>) -> String {
    init_result.map_or("not given".to_owned(), |result| result_text(result as u32))
}

#[cfg(test)]
mod result_tests {
    use super::{init_result_text, result_name, result_text, succeeded};

    /// Every failure of the header's `NVSDK_NGX_Result`, in its order.
    const NAMES: [(u32, &str); 19] = [
        (0xBAD0_0000, "Fail"),
        (0xBAD0_0001, "FeatureNotSupported"),
        (0xBAD0_0002, "PlatformError"),
        (0xBAD0_0003, "FeatureAlreadyExists"),
        (0xBAD0_0004, "FeatureNotFound"),
        (0xBAD0_0005, "InvalidParameter"),
        (0xBAD0_0006, "ScratchBufferTooSmall"),
        (0xBAD0_0007, "NotInitialized"),
        (0xBAD0_0008, "UnsupportedInputFormat"),
        (0xBAD0_0009, "RWFlagMissing"),
        (0xBAD0_000A, "MissingInput"),
        (0xBAD0_000B, "UnableToInitializeFeature"),
        (0xBAD0_000C, "OutOfDate"),
        (0xBAD0_000D, "OutOfGPUMemory"),
        (0xBAD0_000E, "UnsupportedFormat"),
        (0xBAD0_000F, "UnableToWriteToAppDataPath"),
        (0xBAD0_0010, "UnsupportedParameter"),
        (0xBAD0_0011, "Denied"),
        (0xBAD0_0012, "NotImplemented"),
    ];

    #[test]
    fn every_failure_of_the_header_has_its_name() {
        for (at, (result, name)) in NAMES.into_iter().enumerate() {
            assert_eq!(result, 0xBAD0_0000 + at as u32, "{name}");
            assert!(!succeeded(result), "{name}");
            assert_eq!(
                result_name(result).map(|named| named.name),
                Some(name),
                "{result:#x}"
            );
        }
    }

    #[test]
    fn every_name_has_a_meaning_of_its_own() {
        let meanings: std::collections::BTreeSet<&str> = NAMES
            .iter()
            .filter_map(|&(result, _)| result_name(result))
            .map(|named| named.meaning)
            .collect();
        assert_eq!(meanings.len(), NAMES.len(), "{meanings:?}");
        assert!(meanings.iter().all(|meaning| !meaning.is_empty()));
    }

    #[test]
    fn a_result_the_header_names_is_shown_with_its_name_and_meaning() {
        assert_eq!(
            result_text(0xBAD0_0005),
            "0xbad00005 (InvalidParameter: a parameter had the wrong value or type, or a required one was missing)"
        );
        assert_eq!(
            result_text(0xBAD0_0000),
            "0xbad00000 (Fail: a failure of no named kind)"
        );
        assert!(result_text(0xBAD0_0012).starts_with("0xbad00012 (NotImplemented: "));
    }

    #[test]
    fn a_result_the_header_does_not_name_is_shown_as_its_number() {
        // One past the header's last, a success and a number of another library's.
        for (result, shown) in [
            (0xBAD0_0013, "0xbad00013"),
            (1, "0x1"),
            (0x8007_000E, "0x8007000e"),
        ] {
            assert_eq!(result_name(result), None, "{shown}");
            assert_eq!(result_text(result), shown);
        }
    }

    #[test]
    fn a_feature_init_result_is_shown_as_the_result_code_it_is() {
        // 0xBAD0000B as NGX gives it, in a signed integer.
        let shown = init_result_text(Some(0xBAD0_000B_u32 as i32));
        assert!(
            shown.starts_with("0xbad0000b (UnableToInitializeFeature: "),
            "{shown}"
        );
        assert_eq!(init_result_text(Some(1)), "0x1");
        assert_eq!(init_result_text(None), "not given");
    }
}

// The core's exports (`nvsdk_ngx.h`; `__cdecl`, the Win64 convention).
type InitProjectId = unsafe extern "C" fn(
    project: *const u8,
    engine: i32,
    engine_version: *const u8,
    data_path: *const u16,
    device: *mut c_void,
    version: u32,
    info: *const CommonInfo,
) -> u32;
pub(crate) type GetParams = unsafe extern "C" fn(out: *mut *mut Params) -> u32;
pub(crate) type DestroyParams = unsafe extern "C" fn(params: *mut Params) -> u32;
pub(crate) type CreateFeature =
    unsafe extern "C" fn(list: *mut c_void, feature: i32, params: *mut Params, handle: *mut *mut c_void) -> u32;
pub(crate) type EvaluateFeature =
    unsafe extern "C" fn(list: *mut c_void, handle: *const c_void, params: *const Params, progress: *const c_void) -> u32;
pub(crate) type ReleaseFeature = unsafe extern "C" fn(handle: *mut c_void) -> u32;
// Note: `_nvngx.dll`'s direct `NVSDK_NGX_D3D12_Shutdown1` export takes a second
// out-parameter (`remaining: *mut u32`, written unconditionally to report how
// many initialized devices remain — NVIDIA's static `nvsdk_ngx_d.lib` wrapper
// supplies this local pointer so it knows when to unload `_nvngx.dll`).
type Shutdown1 = unsafe extern "C" fn(device: *mut c_void, remaining: *mut u32) -> u32;
type LogCallback = unsafe extern "C" fn(message: *const u8, level: u32, feature: i32);

/// `NVSDK_NGX_FeatureCommonInfo`.
#[repr(C)]
struct CommonInfo {
    paths: *const *const u16,
    path_count: u32,
    internal: *mut c_void,
    log: Option<LogCallback>,
    log_level: u32,
    other_sinks_off: bool,
}

/// `NVSDK_NGX_Parameter`: a C++ object, its virtual function table first.
#[repr(C)]
pub(crate) struct Params {
    vtable: *const usize,
}

/// Where each `Set` and `Get` overload of `NVSDK_NGX_Parameter` is in its
/// table. Declared: `Set` for u64, f32, f64, u32, i32, D3D11, D3D12,
/// pointer, the same eight `Get`, then `Reset`. MSVC places the overloads
/// of one name in reverse order of declaration; which layout the core has
/// is found at start ([`probe`]).
#[derive(Clone, Copy, Debug)]
pub(crate) struct Layout {
    set_u32: usize,
    set_i32: usize,
    set_f32: usize,
    set_d3d12: usize,
    set_pointer: usize,
    get_u32: usize,
    get_i32: usize,
    get_f32: usize,
    name: &'static str,
}

const LAYOUTS: [Layout; 2] = [
    Layout {
        set_u32: 4,
        set_i32: 3,
        set_f32: 6,
        set_d3d12: 1,
        set_pointer: 0,
        get_u32: 12,
        get_i32: 11,
        get_f32: 14,
        name: "overloads in reverse order",
    },
    Layout {
        set_u32: 3,
        set_i32: 4,
        set_f32: 1,
        set_d3d12: 6,
        set_pointer: 7,
        get_u32: 11,
        get_i32: 12,
        get_f32: 9,
        name: "overloads in declared order",
    },
];

/// A parameter map of NGX's and the layout of its table.
#[derive(Clone, Copy)]
pub(crate) struct Map {
    pub(crate) params: *mut Params,
    pub(crate) layout: Layout,
}

impl Map {
    fn slot(&self, index: usize) -> usize {
        // SAFETY: a live map from the core; its table has 17 entries and
        // every index here is below that.
        unsafe { (*self.params).vtable.add(index).read() }
    }

    pub(crate) fn set_u32(&self, name: &std::ffi::CStr, value: u32) {
        // SAFETY: the table's entry for this overload ([`Layout`]).
        let f: unsafe extern "C" fn(*mut Params, *const u8, u32) =
            unsafe { std::mem::transmute(self.slot(self.layout.set_u32)) };
        // SAFETY: a live map and a terminated name.
        unsafe { f(self.params, name.as_ptr().cast(), value) };
    }

    pub(crate) fn set_i32(&self, name: &std::ffi::CStr, value: i32) {
        // SAFETY: as `set_u32`.
        let f: unsafe extern "C" fn(*mut Params, *const u8, i32) =
            unsafe { std::mem::transmute(self.slot(self.layout.set_i32)) };
        // SAFETY: as `set_u32`.
        unsafe { f(self.params, name.as_ptr().cast(), value) };
    }

    pub(crate) fn set_f32(&self, name: &std::ffi::CStr, value: f32) {
        // SAFETY: as `set_u32`.
        let f: unsafe extern "C" fn(*mut Params, *const u8, f32) =
            unsafe { std::mem::transmute(self.slot(self.layout.set_f32)) };
        // SAFETY: as `set_u32`.
        unsafe { f(self.params, name.as_ptr().cast(), value) };
    }

    pub(crate) fn set_resource(&self, name: &std::ffi::CStr, value: *mut c_void) {
        // SAFETY: as `set_u32`.
        let f: unsafe extern "C" fn(*mut Params, *const u8, *mut c_void) =
            unsafe { std::mem::transmute(self.slot(self.layout.set_d3d12)) };
        // SAFETY: as `set_u32`; NGX holds no reference to the resource.
        unsafe { f(self.params, name.as_ptr().cast(), value) };
    }

    /// A pointer the feature reads at its evaluation (a matrix): it must stay
    /// valid until then.
    pub(crate) fn set_pointer(&self, name: &std::ffi::CStr, value: *const c_void) {
        // SAFETY: as `set_u32`.
        let f: unsafe extern "C" fn(*mut Params, *const u8, *const c_void) =
            unsafe { std::mem::transmute(self.slot(self.layout.set_pointer)) };
        // SAFETY: as `set_u32`.
        unsafe { f(self.params, name.as_ptr().cast(), value) };
    }

    /// A `Get` overload into eight bytes (wider than any of the kinds read).
    fn get(&self, index: usize, name: &std::ffi::CStr) -> Option<u64> {
        let mut out = 0u64;
        // SAFETY: the table's entry; every overload takes a pointer to at
        // most eight bytes.
        let f: unsafe extern "C" fn(*const Params, *const u8, *mut u64) -> u32 =
            unsafe { std::mem::transmute(self.slot(index)) };
        // SAFETY: a live map, a terminated name and eight writable bytes.
        let result = unsafe { f(self.params, name.as_ptr().cast(), &mut out) };
        succeeded(result).then_some(out)
    }

    pub(crate) fn get_i32(&self, name: &std::ffi::CStr) -> Option<i32> {
        self.get(self.layout.get_i32, name).map(|v| v as u32 as i32)
    }

    pub(crate) fn get_u32(&self, name: &std::ffi::CStr) -> Option<u32> {
        self.get(self.layout.get_u32, name).map(|v| v as u32)
    }
}

/// Backing storage kept alive for `NVSDK_NGX_FeatureCommonInfo` without leaking.
struct OwnedCommonInfo {
    _wide_paths: Vec<Box<[u16]>>,
    _path_ptrs: Box<[*const u16]>,
    _info: Box<CommonInfo>,
}

/// The core's functions and what init gave.
pub(crate) struct Ngx {
    pub(crate) capability: GetParams,
    pub(crate) allocate: GetParams,
    pub(crate) destroy: DestroyParams,
    pub(crate) create: CreateFeature,
    pub(crate) evaluate: EvaluateFeature,
    pub(crate) release: ReleaseFeature,
    shutdown1: Option<Shutdown1>,
    device: usize,
    _common_info: OwnedCommonInfo,
    pub(crate) layout: Layout,
    preset: u32,
    negate_jitter: bool,
}

// SAFETY: function pointers into the core, owned immutable init buffers, and plain values.
unsafe impl Send for Ngx {}
// SAFETY: as above; calls into NGX go under [`LOCK`].
unsafe impl Sync for Ngx {}

static NGX: OnceLock<Ngx> = OnceLock::new();
/// Set once [`begin_shutdown`] starts tearing down NGX for the host device.
static SHUTDOWN: AtomicBool = AtomicBool::new(false);
/// Set once `NVSDK_NGX_D3D12_Shutdown1` has been invoked.
static SHUTDOWN_DONE: AtomicBool = AtomicBool::new(false);
/// Count of NGX evaluations recorded into command lists that have not yet
/// retired from the GPU (or been discarded).
static IN_FLIGHT_EVALS: AtomicUsize = AtomicUsize::new(0);

struct EvalGuard;

impl EvalGuard {
    fn new() -> Self {
        IN_FLIGHT_EVALS.fetch_add(1, Release);
        Self
    }
}

impl Drop for EvalGuard {
    fn drop(&mut self) {
        IN_FLIGHT_EVALS.fetch_sub(1, Release);
    }
}

/// Number of NGX evaluations currently recorded in unretired command lists.
pub(crate) fn in_flight_evals() -> usize {
    IN_FLIGHT_EVALS.load(Acquire)
}

/// True once NGX shutdown has begun.
pub(crate) fn is_shutting_down() -> bool {
    SHUTDOWN.load(Acquire)
}

/// Live DLSS Super Resolution features tracked weakly so [`finish_shutdown`]
/// releases every feature via `NVSDK_NGX_D3D12_ReleaseFeature` before invoking
/// `NVSDK_NGX_D3D12_Shutdown1` (even when the title exits without calling
/// `ffxDestroyContext`).
static LIVE_FEATURES: Mutex<Vec<Weak<Feature>>> = Mutex::new(Vec::new());

/// NGX, once [`prepare`] made it ready (and before [`begin_shutdown`]).
/// Used for creating or evaluating features; returns `None` once shutdown starts.
pub(crate) fn ngx() -> Option<&'static Ngx> {
    if SHUTDOWN.load(Acquire) {
        return None;
    }
    NGX.get()
}

/// NGX for releasing an existing feature handle before `NVSDK_NGX_D3D12_Shutdown1`
/// has run. Must be called under [`lock`]; returns `None` once `Shutdown1` has begun.
pub(crate) fn ngx_for_release() -> Option<&'static Ngx> {
    if SHUTDOWN_DONE.load(Acquire) {
        return None;
    }
    NGX.get()
}

/// Phase 1 of NGX shutdown: prevents any new NGX feature creations or
/// evaluations from being recorded into command lists. Returns `true` when
/// NGX was initialized on this device.
pub(crate) fn begin_shutdown() -> bool {
    if NGX.get().is_none() {
        return false;
    }
    let _held = lock();
    SHUTDOWN.store(true, Release);
    true
}

/// Phase 2 of NGX shutdown: releases all remaining live DLSS SR features and
/// then invokes `NVSDK_NGX_D3D12_Shutdown1` after the caller has drained all
/// in-flight NGX command lists from the GPU.
pub(crate) fn finish_shutdown() {
    let Some(ngx) = NGX.get() else { return };
    // Collect live features before taking `LOCK` so lock ordering stays acyclic.
    let live: Vec<Arc<Feature>> = {
        let mut tracked = LIVE_FEATURES.lock().unwrap_or_else(|e| e.into_inner());
        tracked.drain(..).filter_map(|w| w.upgrade()).collect()
    };
    let _held = lock();
    if SHUTDOWN_DONE.swap(true, AcqRel) {
        return;
    }
    let mut released_count = 0usize;
    for feature in &live {
        if feature.release_locked(ngx) {
            released_count += 1;
        }
    }
    if released_count != 0 {
        tracing::info!(features = released_count, "DLSS: released live SR features before NGX shutdown");
    }
    if let Some(shutdown1) = ngx.shutdown1 {
        let mut remaining: u32 = 0;
        // SAFETY: `device` is the live host D3D12 device passed to `Init_ProjectID`,
        // `remaining` is a valid writable `u32` required by `_nvngx.dll`'s internal
        // `Shutdown1(ID3D12Device*, uint32_t*)` ABI, all in-flight NGX command lists
        // have completed on the GPU, all live features have been released, and `LOCK`
        // prevents concurrent NGX calls.
        let result = unsafe { shutdown1(ngx.device as *mut c_void, &mut remaining) };
        if succeeded(result) {
            tracing::info!(remaining, "DLSS: NGX shut down cleanly (NVSDK_NGX_D3D12_Shutdown1)");
        } else {
            tracing::warn!(result = %result_text(result), remaining, "DLSS: NVSDK_NGX_D3D12_Shutdown1 returned an error");
        }
    }
}

/// NGX's calls are not thread-safe: every one goes under this.
static LOCK: Mutex<()> = Mutex::new(());

pub(crate) fn lock() -> std::sync::MutexGuard<'static, ()> {
    LOCK.lock().unwrap_or_else(|e| e.into_inner())
}

/// A UTF-16 string, terminated.
fn wide(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(Some(0)).collect()
}

/// The folders the registry names for NGX's core, in the order NVIDIA's
/// own loader reads them (`nvsdk_ngx_loader.h`): the driver's keys (a
/// driver installed into the driver store), then the older location, which
/// is the one Wine and Proton set. The loader's first source, a query of
/// the adapter for the same path, is not made.
fn core_folders() -> Vec<String> {
    [
        (r"SYSTEM\CurrentControlSet\Services\nvlddmkm\Parameters\NGXCore", "NGXPath"),
        (r"SYSTEM\CurrentControlSet\Services\nvlddmkm\NGXCore", "NGXPath"),
        (r"SOFTWARE\NVIDIA Corporation\Global\NGXCore", "FullPath"),
    ]
    .into_iter()
    .filter_map(|(key, value)| registry_text(key, value))
    .collect()
}

/// A text value under `HKEY_LOCAL_MACHINE`.
fn registry_text(key: &str, value: &str) -> Option<String> {
    use windows_sys::Win32::System::Registry::{HKEY_LOCAL_MACHINE, RRF_RT_REG_SZ, RegGetValueW};
    let key = wide(key);
    let value = wide(value);
    let mut buffer = vec![0u16; 1024];
    let mut bytes = (buffer.len() * 2) as u32;
    // SAFETY: terminated strings and a buffer of `bytes` bytes.
    let status = unsafe {
        RegGetValueW(
            HKEY_LOCAL_MACHINE,
            key.as_ptr(),
            value.as_ptr(),
            RRF_RT_REG_SZ,
            std::ptr::null_mut(),
            buffer.as_mut_ptr().cast(),
            &mut bytes,
        )
    };
    if status != 0 {
        return None;
    }
    let len = buffer.iter().position(|&c| c == 0).unwrap_or(buffer.len());
    Some(String::from_utf16_lossy(&buffer[..len]))
}

/// Loads NGX's core: from the registry's folders, else by name.
fn load_core() -> Result<(usize, String), String> {
    use windows_sys::Win32::System::LibraryLoader::LoadLibraryW;
    let mut tried = Vec::new();
    let named = core_folders().into_iter().map(|folder| format!(r"{}\_nvngx.dll", folder.trim_end_matches('\\')));
    for path in named.chain(["_nvngx.dll".to_owned(), "nvngx.dll".to_owned()]) {
        let w = wide(&path);
        // SAFETY: a terminated path.
        let module = unsafe { LoadLibraryW(w.as_ptr()) };
        if !module.is_null() {
            return Ok((module as usize, path));
        }
        tried.push(path);
    }
    Err(format!("no NGX core ({})", tried.join(", ")))
}

fn export(module: usize, name: &std::ffi::CStr) -> Result<usize, String> {
    use windows_sys::Win32::System::LibraryLoader::GetProcAddress;
    // SAFETY: a loaded module and a terminated name.
    match unsafe { GetProcAddress(module as _, name.as_ptr().cast()) } {
        Some(f) => Ok(f as usize),
        None => Err(format!("the NGX core has no {}", name.to_string_lossy())),
    }
}

/// The model folder (`LARP_DLSS_PATH`), or `dlss\` beside `larp.exe` if present:
/// NGX looks for its models there after the program's own folder.
pub(crate) fn model_folder() -> Option<String> {
    folder_of(std::env::var("LARP_DLSS_PATH").ok()).or_else(|| {
        std::env::current_exe()
            .ok()
            .and_then(|e| e.parent().map(|d| d.join("dlss")))
            .filter(|d| d.is_dir())
            .map(|d| d.display().to_string())
    })
}

/// The folder a variable of the value `value` names, without the spaces
/// and quotes cmd keeps (`set LARP_DLSS_PATH="D:\My Games\dlss"`): none where
/// it is not set or nothing is left.
fn folder_of(value: Option<String>) -> Option<String> {
    value
        .and_then(|v| larp_core::config::env_path_value(std::ffi::OsStr::new(&v)))
        .map(|p| p.display().to_string())
}

#[cfg(test)]
#[test]
fn a_variable_that_is_unset_empty_or_blank_names_no_folder() {
    for value in [None, Some(""), Some("  "), Some("\t")] {
        assert_eq!(folder_of(value.map(str::to_owned)), None, "{value:?}");
    }
    let named = Some(r"C:\Larp\bin\dlss".to_owned());
    assert_eq!(folder_of(named.clone()), named);
    for value in [r#""C:\Larp\bin\dlss""#, r"C:\Larp\bin\dlss ", r#" "C:\Larp\bin\dlss" "#] {
        assert_eq!(folder_of(Some(value.to_owned())), named, "{value:?}");
    }
    assert_eq!(folder_of(Some(r#""""#.to_owned())), None);
}

/// NGX's own log lines (`LARP_DLSS_LOG=1`).
unsafe extern "C" fn ngx_log(message: *const u8, _level: u32, _feature: i32) {
    if message.is_null() {
        return;
    }
    // SAFETY: NGX passes a terminated string, valid for the call.
    let text = unsafe { std::ffi::CStr::from_ptr(message.cast()) };
    // This callback is registered only when LARP_DLSS_LOG=1. Keep it at INFO
    // so an opt-in NGX capture is available in ordinary release builds too;
    // the release logging cap intentionally filters DEBUG events.
    tracing::info!(
        "NGX: the library says: {}",
        text.to_string_lossy().trim_end()
    );
}

/// Which layout the core's parameter maps have: an integer and a float set
/// and read back on a map of its own. None if neither layout reads them.
fn probe(allocate: GetParams, destroy: DestroyParams) -> Option<Layout> {
    for layout in LAYOUTS {
        let mut params = std::ptr::null_mut();
        // SAFETY: the core's export; it writes the map's pointer.
        if !succeeded(unsafe { allocate(&mut params) }) || params.is_null() {
            return None;
        }
        let map = Map { params, layout };
        map.set_u32(c"larp.probe.u32", 0x1234_5678);
        map.set_f32(c"larp.probe.f32", 2.5);
        let whole = map.get_u32(c"larp.probe.u32") == Some(0x1234_5678)
            && map.get(layout.get_f32, c"larp.probe.f32").map(|v| v as u32) == Some(2.5f32.to_bits());
        // SAFETY: a map from `allocate`.
        unsafe { destroy(params) };
        if whole {
            return Some(layout);
        }
    }
    None
}

/// The preset asked (`LARP_DLSS_PRESET`: `auto`/`default`, a letter `A`..`O`,
/// or a number `0`..`15`), else NVIDIA's per-mode `Default` (`0`).
/// Read once, at NGX's start: a value it does not know is said once.
fn preset() -> u32 {
    let value = std::env::var("LARP_DLSS_PRESET").ok();
    parse_preset(value.as_deref()).unwrap_or_else(|v| {
        tracing::warn!(
            "LARP_DLSS_PRESET=\"{v}\" is no preset NGX has (auto/default, A to O, or 0 to 15): NVIDIA default (0) is asked"
        );
        PRESET_DEFAULT
    })
}

/// `LARP_DLSS_PRESET`'s value as NGX's preset number: `A`..`O` are 1..15,
/// and a number is taken as it is if NGX has it (0, its per-mode default, to 15).
/// Unset, blank, `auto`, or `default` maps to `0` (`NVSDK_NGX_DLSS_Hint_Render_Preset_Default`);
/// anything else is the trimmed value, refused.
fn parse_preset(value: Option<&str>) -> Result<u32, &str> {
    let v = value.unwrap_or("").trim();
    if v.is_empty() || v.eq_ignore_ascii_case("auto") || v.eq_ignore_ascii_case("default") {
        return Ok(PRESET_DEFAULT);
    }
    match v.parse::<u32>() {
        Ok(n @ 0..=15) => Ok(n),
        Ok(_) => Err(v),
        Err(_) => match v.to_ascii_uppercase().as_bytes() {
            [c @ b'A'..=b'O'] => Ok(u32::from(c - b'A') + 1),
            _ => Err(v),
        },
    }
}

fn preset_name(preset: u32) -> String {
    match preset {
        0 => "Auto (NVIDIA default)".to_owned(),
        1..=15 => char::from(b'A' + (preset - 1) as u8).to_string(),
        n => n.to_string(),
    }
}

/// Makes NGX ready on the host device, before the title runs: loads the
/// core, initialises it with a project identifier, asks whether DLSS is
/// there and checks the parameter maps' layout. Ok: the line to print;
/// Err: why DLSS is not used.
pub fn prepare() -> Result<String, String> {
    let _zone = larp_tracy::zone!("upscaler: prepare");
    let host = crate::host::host().ok_or("no host D3D12 device")?;
    let (module, core) = load_core()?;
    let init = export(module, c"NVSDK_NGX_D3D12_Init_ProjectID")?;
    let get_capability = export(module, c"NVSDK_NGX_D3D12_GetCapabilityParameters")?;
    let allocate = export(module, c"NVSDK_NGX_D3D12_AllocateParameters")?;
    let destroy = export(module, c"NVSDK_NGX_D3D12_DestroyParameters")?;
    let create = export(module, c"NVSDK_NGX_D3D12_CreateFeature")?;
    let evaluate = export(module, c"NVSDK_NGX_D3D12_EvaluateFeature")?;
    let release = export(module, c"NVSDK_NGX_D3D12_ReleaseFeature")?;
    let shutdown1 = export(module, c"NVSDK_NGX_D3D12_Shutdown1").ok();
    // SAFETY: the core's exports, of these signatures (`nvsdk_ngx.h`).
    let (init, get_capability, allocate, destroy, create, evaluate, release, shutdown1): (
        InitProjectId,
        GetParams,
        GetParams,
        DestroyParams,
        CreateFeature,
        EvaluateFeature,
        ReleaseFeature,
        Option<Shutdown1>,
    ) = unsafe {
        (
            std::mem::transmute::<usize, InitProjectId>(init),
            std::mem::transmute::<usize, GetParams>(get_capability),
            std::mem::transmute::<usize, GetParams>(allocate),
            std::mem::transmute::<usize, DestroyParams>(destroy),
            std::mem::transmute::<usize, CreateFeature>(create),
            std::mem::transmute::<usize, EvaluateFeature>(evaluate),
            std::mem::transmute::<usize, ReleaseFeature>(release),
            shutdown1.map(|f| std::mem::transmute::<usize, Shutdown1>(f)),
        )
    };
    // The model's folder, searched after the program's own (or `dlss\` beside `larp.exe`).
    let model = model_folder();
    // Owned inside `Ngx` for the full lifetime of NGX (NGX may search paths after init).
    let wide_paths: Vec<Box<[u16]>> = model.as_deref().map(|p| wide(p).into_boxed_slice()).into_iter().collect();
    let path_ptrs: Box<[*const u16]> = wide_paths.iter().map(|w| w.as_ptr()).collect();
    let log = std::env::var_os("LARP_DLSS_LOG").is_some_and(|v| v == "1");
    let info = Box::new(CommonInfo {
        paths: if path_ptrs.is_empty() { std::ptr::null() } else { path_ptrs.as_ptr() },
        path_count: path_ptrs.len() as u32,
        internal: std::ptr::null_mut(),
        log: log.then_some(ngx_log as LogCallback),
        log_level: u32::from(log),
        other_sinks_off: false,
    });
    let info_ptr: *const CommonInfo = &*info;
    // NGX writes its own files (logs) under this folder.
    let data = wide(&std::env::temp_dir().to_string_lossy());
    // SAFETY: the export, with terminated strings, the live host device and
    // an information block stored inside `Ngx` for the run.
    let result = unsafe {
        init(
            PROJECT_ID.as_ptr().cast(),
            NGX_ENGINE_CUSTOM,
            c"1.0".as_ptr().cast(),
            data.as_ptr(),
            host.device.as_raw(),
            NGX_VERSION_API,
            info_ptr,
        )
    };
    if !succeeded(result) {
        return Err(format!(
            "NGX init refused ({}; core {core})",
            result_text(result)
        ));
    }
    let layout = probe(allocate, destroy).ok_or("NGX's parameter maps have neither known layout")?;
    let mut caps = std::ptr::null_mut();
    // SAFETY: the export; it writes the map's pointer.
    let result = unsafe { get_capability(&mut caps) };
    if !succeeded(result) || caps.is_null() {
        return Err(format!(
            "NGX gave no capability parameters ({})",
            result_text(result)
        ));
    }
    let map = Map { params: caps, layout };
    let available = map.get_i32(c"SuperSampling.Available");
    let old_driver = map.get_i32(c"SuperSampling.NeedsUpdatedDriver");
    let init_result = map.get_i32(c"SuperSampling.FeatureInitResult");
    let rr = (crate::rr::mode() != crate::rr::Mode::Off).then(|| {
        rr_capability(
            map.get_i32(c"SuperSamplingDenoising.Available"),
            map.get_i32(c"SuperSamplingDenoising.NeedsUpdatedDriver"),
            map.get_i32(c"SuperSamplingDenoising.FeatureInitResult"),
            || rr_runtime_present(model.as_deref()),
        )
    });
    // SAFETY: a map from `get_capability`, which the caller destroys.
    unsafe { destroy(caps) };
    if old_driver.is_some_and(|v| v != 0) {
        return Err("DLSS needs a newer driver".to_owned());
    }
    if available != Some(1) {
        return Err(format!(
            "DLSS is not available (SuperSampling.Available {available:?}, FeatureInitResult {}; \
             model folder {})",
            init_result_text(init_result),
            model.as_deref().unwrap_or("none: LARP_DLSS_PATH unset")
        ));
    }
    let preset = preset();
    let negate_jitter = parse_negate_jitter(std::env::var("LARP_DLSS_JITTER").ok().as_deref());
    let _ = NGX.set(Ngx {
        capability: get_capability,
        allocate,
        destroy,
        create,
        evaluate,
        release,
        shutdown1,
        device: host.device.as_raw() as usize,
        _common_info: OwnedCommonInfo {
            _wide_paths: wide_paths,
            _path_ptrs: path_ptrs,
            _info: info,
        },
        layout,
        preset,
        negate_jitter,
    });
    let rr = rr.and_then(crate::rr::prepared).map_or(String::new(), |line| format!("; {line}"));
    Ok(format!(
        "NGX core {core}, model folder {}, preset {}, parameter maps with {}{}{rr}",
        model.as_deref().unwrap_or("none (the program's own)"),
        preset_name(preset),
        layout.name,
        if negate_jitter { ", jitter negated (LARP_DLSS_JITTER=negate)" } else { "" }
    ))
}

/// Whether NGX offers Ray Reconstruction, from its capability parameters
/// (`SuperSamplingDenoising.*`), and its model can be found (`present`,
/// asked only then), or why not.
fn rr_capability(
    available: Option<i32>,
    old_driver: Option<i32>,
    init_result: Option<i32>,
    present: impl FnOnce() -> bool,
) -> Result<(), String> {
    if old_driver.is_some_and(|v| v != 0) {
        return Err("it needs a newer driver".to_owned());
    }
    if available != Some(1) {
        return Err(format!(
            "SuperSamplingDenoising.Available {available:?}, FeatureInitResult {}",
            init_result_text(init_result)
        ));
    }
    if !present() {
        return Err("nvngx_dlssd.dll is not loaded and not in the model folder, beside larp.exe or in the working \
                    folder"
            .to_owned());
    }
    Ok(())
}

/// Whether the Ray Reconstruction model (`nvngx_dlssd.dll`) is reachable:
/// loaded, in the model folder, beside the program or in the working
/// folder. NGX loads it itself; this only decides whether to try.
fn rr_runtime_present(model: Option<&str>) -> bool {
    const DLL: &str = "nvngx_dlssd.dll";
    let name = wide(DLL);
    // SAFETY: a terminated name; nothing is loaded.
    let loaded = unsafe { windows_sys::Win32::System::LibraryLoader::GetModuleHandleW(name.as_ptr()) };
    !loaded.is_null()
        || model.is_some_and(|dir| std::path::Path::new(dir).join(DLL).is_file())
        || std::env::current_exe().ok().is_some_and(|exe| exe.with_file_name(DLL).is_file())
        || std::path::Path::new(DLL).is_file()
}

/// `LARP_DLSS_JITTER=negate`, as [`larp_core::switch::word`] reads it.
fn parse_negate_jitter(value: Option<&str>) -> bool {
    let value = value.map(std::ffi::OsStr::new);
    larp_core::switch::word_in("LARP_DLSS_JITTER", value, &["negate"]).is_some()
}

/// The title's mode pick went through the detour: `picked` is what the
/// title's function gave, `answered` what the title is told.
pub fn mode_picked(picked: u32, answered: u32) {
    static SAID: AtomicBool = AtomicBool::new(false);
    if picked != answered && !SAID.swap(true, Relaxed) {
        tracing::debug!(picked, answered, "upscaler: the title's mode pick answered with FidelityFX in place of its own, run by DLSS or FSR");
    }
    FORCED.fetch_add(u64::from(picked != answered), Relaxed);
}

/// A DLSS feature and the parameter map it is evaluated with. Released
/// when the last share goes: the context's, and each host list's that
/// evaluated it ([`crate::host::HostList::hold`]), let go once it has run.
struct Feature {
    handle: usize,
    params: usize,
    released: AtomicBool,
    history: History,
    /// Render and output size it was made for.
    render: [u32; 2],
    output: [u32; 2],
    /// True if NGX computes exposure for this feature.
    auto_exposure: bool,
}

impl Feature {
    /// Releases the NGX handle and parameter map once. Caller must hold [`lock`]
    /// and guarantee no GPU command list still references this feature.
    fn release_locked(&self, ngx: &Ngx) -> bool {
        if self.released.swap(true, AcqRel) {
            return false;
        }
        // SAFETY: a handle and a map from the core, used by nothing that is
        // still to run (every list that evaluated it held a share or GPU was drained).
        unsafe {
            let result = (ngx.release)(self.handle as *mut c_void);
            if !succeeded(result) {
                tracing::warn!(result = %result_text(result), "DLSS: a feature could not be released");
            }
            (ngx.destroy)(self.params as *mut Params);
        }
        RELEASED.fetch_add(1, Relaxed);
        true
    }
}

/// Only the dispatch following a successful evaluation can reproject from
/// this feature's history. The title's motion vectors span one frame.
#[derive(Default)]
struct History {
    /// Context dispatches start at one. Zero means the feature has no history.
    next_dispatch: AtomicU64,
}

impl History {
    /// Called under the NGX lock, together with the evaluation.
    fn needs_reset(&self, dispatch: u64, title_reset: bool) -> bool {
        title_reset || self.next_dispatch.load(Relaxed) != dispatch
    }

    /// Whether the feature has a history that `dispatch` does not follow:
    /// one or more dispatches since its last evaluation never reached NGX.
    fn skipped(&self, dispatch: u64) -> bool {
        let next = self.next_dispatch.load(Relaxed);
        next != 0 && next != dispatch
    }

    fn evaluated(&self, dispatch: u64, result: u32) {
        self.next_dispatch.store(if succeeded(result) { dispatch.wrapping_add(1) } else { 0 }, Relaxed);
    }
}

impl Drop for Feature {
    fn drop(&mut self) {
        let _held = lock();
        if let Some(ngx) = ngx_for_release() {
            self.release_locked(ngx);
        }
    }
}

/// A context the title made.
struct Context {
    flags: u32,
    max_render: [u32; 2],
    max_upscale: [u32; 2],
    feature: Mutex<Option<Arc<Feature>>>,
    /// Includes dispatches for which the title's list or inputs were unavailable.
    dispatches: AtomicU64,
    /// What the last feature that could not be made was asked for (render
    /// and output size, auto exposure): not tried again as long as the
    /// title asks the same.
    refused: Mutex<Option<([u32; 2], [u32; 2], bool)>>,
    /// Made for FSR: the runtime's side ([`crate::fsr`]); none, for DLSS.
    fsr: Option<crate::fsr::Context>,
    /// Ray Reconstruction's feature, beside Super Resolution's ([`crate::rr`]).
    rr: Mutex<RrSlot>,
    /// When its last dispatch that Ray Reconstruction was asked for came
    /// ([`crate::host::now_us`]; 0 none yet).
    last_dispatch_us: AtomicU64,
}

/// A context's Ray Reconstruction feature, and the render and output size
/// NGX last refused to make one for, with the dispatch it refused at (tried
/// again for the same sizes after [`RR_RETRY_AFTER`] dispatches; each
/// refusal counts toward giving up for the run, `crate::rr::refused`).
#[derive(Default)]
struct RrSlot {
    feature: Option<Arc<Feature>>,
    refused: Option<(([u32; 2], [u32; 2]), u64)>,
}

/// Dispatches between tries to make the Ray Reconstruction feature for sizes
/// NGX refused: about two seconds at 60 frames a second.
const RR_RETRY_AFTER: u64 = 120;

/// Whether the Ray Reconstruction feature for `sizes` may be tried at
/// `dispatch`, given NGX's last refusal; Err: the dispatches left to wait.
fn rr_retry(refused: Option<(([u32; 2], [u32; 2]), u64)>, sizes: ([u32; 2], [u32; 2]), dispatch: u64) -> Result<(), u64> {
    match refused {
        Some((at_sizes, at)) if at_sizes == sizes && dispatch.wrapping_sub(at) < RR_RETRY_AFTER => {
            Err(RR_RETRY_AFTER - dispatch.wrapping_sub(at))
        }
        _ => Ok(()),
    }
}

/// A dispatch this long after its context's last one starts Ray
/// Reconstruction's history anew. Consecutive dispatches can straddle a pause
/// (a menu that stops the upscaler, a load, the window in the background) even
/// when the title reports a normal frame time and asks for no reset: the
/// history is then of another moment. LarpCity measures the gap on the host
/// (c8334936, #239), as Victory-Suspect 1.0.1 does. Here only Ray
/// Reconstruction takes it, with its guide pass's history and the frame
/// generated from its picture: Super Resolution keeps the title's own reset.
const PAUSE_US: u64 = 1_000_000;

/// Dispatches whose history was started anew for a pause, since the start.
static PAUSES: AtomicU64 = AtomicU64::new(0);

/// How long the dispatch at `now_us` came after the one before it (`last`,
/// which then holds `now_us`), if that is over [`PAUSE_US`]; never on the
/// first.
fn pause(last: &AtomicU64, now_us: u64) -> Option<u64> {
    let now_us = now_us.max(1);
    let before = last.swap(now_us, Relaxed);
    let gap = now_us.saturating_sub(before);
    (before != 0 && gap > PAUSE_US).then_some(gap)
}

/// Which DLSS feature [`make_feature`] makes.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Kind {
    SuperResolution,
    RayReconstruction,
}


/// Since the start: features made and released, the detour's answers that
/// were not the title's.
static CREATED: AtomicU64 = AtomicU64::new(0);
static RELEASED: AtomicU64 = AtomicU64::new(0);
static FORCED: AtomicU64 = AtomicU64::new(0);
/// Since the last report: evaluations, failed evaluations or creations,
/// resets asked, dispatches with nothing recorded (no host list or
/// resource), dispatches without an exposure texture, queries by type
/// (phase count, jitter, memory, other), and descriptions not known.
static EVALUATED: AtomicU64 = AtomicU64::new(0);
static FAILED: AtomicU64 = AtomicU64::new(0);
static RESETS: AtomicU64 = AtomicU64::new(0);
static SKIPPED: AtomicU64 = AtomicU64::new(0);

// Legend[FAC] (FiXaFAiL): only regular builds retain these across the 5 s report.
pub(crate) fn bench_dlss() -> Option<[u64; 5]> {
    (!cfg!(feature = "diagnostics")).then(|| {
        [
            CREATED.load(Relaxed),
            EVALUATED.load(Relaxed),
            FAILED.load(Relaxed),
            SKIPPED.load(Relaxed),
            RESETS.load(Relaxed),
        ]
    })
}
static NO_EXPOSURE: AtomicU64 = AtomicU64::new(0);
static QUERIES: [AtomicU64; 4] = [const { AtomicU64::new(0) }; 4];
/// The last dispatch's render and output size.
static SIZES: [AtomicU32; 4] = [const { AtomicU32::new(0) }; 4];
/// The render and the output size of the last picture an upscaler of ours
/// made (zeros before the first).
pub(crate) fn last_sizes() -> [u32; 4] {
    SIZES.each_ref().map(|s| s.load(Relaxed))
}

/// The jitter passed since the last report: x and y, least and most.
static JITTER: Mutex<Option<[f32; 4]>> = Mutex::new(None);
/// Diagnostics: the pre-exposure passed since the last report, least and
/// most, and how many were not finite.
#[cfg(feature = "diagnostics")]
static PRE_EXPOSURE: Mutex<Option<([f32; 2], u64)>> = Mutex::new(None);

/// Diagnostics: what a dispatch asks, as far as it stays the same from
/// frame to frame: the five resources (colour, depth, motion vectors,
/// exposure, output), the render and output sizes, a reset, and whether
/// the pre-exposure and the frame's time are finite and above 0.
#[cfg(feature = "diagnostics")]
#[derive(Clone, Copy, PartialEq, Eq)]
struct Asked {
    resources: [usize; 5],
    sizes: [u32; 4],
    reset: bool,
    sound: [bool; 2],
}

/// Diagnostics: a line at each dispatch that asks something other than the
/// one before it ([`Asked`]), the first 200: the log then has the frame at
/// which the title changed a resource, asked a reset or passed a value no
/// evaluation can use (a picture that goes black and stays so after a
/// change of scene is one of these, or is not the upscaler's).
#[cfg(feature = "diagnostics")]
fn asked(now: Asked, pre_exposure: f32, frame_ms: f32) {
    static LAST: Mutex<Option<Asked>> = Mutex::new(None);
    static SAID: AtomicU64 = AtomicU64::new(0);
    {
        let mut p = PRE_EXPOSURE.lock().unwrap_or_else(|e| e.into_inner());
        let p = p.get_or_insert(([f32::MAX, f32::MIN], 0));
        if pre_exposure.is_finite() {
            p.0 = [p.0[0].min(pre_exposure), p.0[1].max(pre_exposure)];
        } else {
            p.1 += 1;
        }
    }
    let mut last = LAST.lock().unwrap_or_else(|e| e.into_inner());
    if *last == Some(now) {
        return;
    }
    let first = last.is_none();
    *last = Some(now);
    drop(last);
    if first || SAID.fetch_add(1, Relaxed) >= 200 {
        return;
    }
    let [colour, depth, vectors, exposure, output] = now.resources;
    tracing::debug!(
        frame = crate::frame::current(),
        colour = format_args!("{colour:#x}"),
        depth = format_args!("{depth:#x}"),
        motion_vectors = format_args!("{vectors:#x}"),
        exposure = format_args!("{exposure:#x}"),
        output = format_args!("{output:#x}"),
        render = format_args!("{}x{}", now.sizes[0], now.sizes[1]),
        upscale = format_args!("{}x{}", now.sizes[2], now.sizes[3]),
        reset = now.reset,
        pre_exposure,
        frame_ms,
        "upscaler: a dispatch asks other than the one before it"
    );
}

fn header_type(desc: *const u8) -> u64 {
    // SAFETY: the title passes a description, its type first.
    unsafe { desc.cast::<u64>().read_unaligned() }
}

fn read<T: Copy>(desc: *const u8, offset: usize) -> T {
    // SAFETY: a field of the description the title passed, by the layout
    // of `ffx_upscale.h`.
    unsafe { desc.add(offset).cast::<T>().read_unaligned() }
}

/// `ffxCreateContext(context, description, allocator)`: a context for the
/// upscaler taken ([`upscaler_of`]), fixed for its life; with the title's
/// own taken (the title took the FidelityFX path itself), for the default.
/// A context is written whatever the runtime answered: the title does not
/// test the result (`gctx_ffx_fsr_create_context_q`).
pub extern "system" fn create_context(context: *mut *mut c_void, desc: *const u8, _alloc: *const c_void) -> u32 {
    let _zone = larp_tracy::zone!("upscaler: create context");
    if context.is_null() || desc.is_null() {
        return FFX_PARAMETER;
    }
    if header_type(desc) != CREATE_UPSCALE {
        once_unknown("create", header_type(desc));
        return FFX_UNKNOWN_DESCTYPE;
    }
    let upscaler = match upscaler_of(taken()) {
        OWN => [DLSS, FSR, DITTO].into_iter().find(|&u| ready(u)).unwrap_or(DLSS),
        u => u,
    };
    let (fsr, code) = match upscaler {
        FSR | DITTO => {
            let library = if upscaler == DITTO { crate::ffx::Library::Ditto } else { crate::ffx::Library::Amd };
            let (fsr, code) = crate::fsr::create(library, desc);
            (Some(fsr), code)
        }
        _ => (None, FFX_OK),
    };
    let ctx = Context {
        flags: read(desc, 0x10),
        max_render: [read(desc, 0x14), read(desc, 0x18)],
        max_upscale: [read(desc, 0x1C), read(desc, 0x20)],
        feature: Mutex::new(None),
        dispatches: AtomicU64::new(0),
        refused: Mutex::new(None),
        fsr,
        rr: Mutex::new(RrSlot::default()),
        last_dispatch_us: AtomicU64::new(0),
    };
    crate::rr::invalidate("the title made its upscaler context");
    tracing::info!(
        upscaler = name(upscaler),
        flags = format_args!("{:#x}", ctx.flags),
        hdr = ctx.flags & FFX_HDR != 0,
        depth_inverted = ctx.flags & FFX_DEPTH_INVERTED != 0,
        auto_exposure = ctx.flags & FFX_AUTO_EXPOSURE != 0,
        max_render = format_args!("{}x{}", ctx.max_render[0], ctx.max_render[1]),
        max_upscale = format_args!("{}x{}", ctx.max_upscale[0], ctx.max_upscale[1]),
        "upscaler: the title made its FidelityFX context"
    );
    // SAFETY: the title's slot for the context.
    unsafe { context.write(Box::into_raw(Box::new(ctx)).cast()) };
    code
}

/// `ffxDestroyContext(context, allocator)`.
pub extern "system" fn destroy_context(context: *mut *mut c_void, _alloc: *const c_void) -> u32 {
    if context.is_null() {
        return FFX_PARAMETER;
    }
    // SAFETY: the title's slot, holding what `create_context` wrote.
    let ctx = unsafe { context.read() };
    if ctx.is_null() {
        return FFX_PARAMETER;
    }
    // SAFETY: made by `create_context`; the title destroys it once.
    drop(unsafe { Box::from_raw(ctx.cast::<Context>()) });
    crate::rr::invalidate("the title destroyed its upscaler context");
    // SAFETY: the title's slot.
    unsafe { context.write(std::ptr::null_mut()) };
    tracing::debug!("upscaler: the title destroyed its FidelityFX context");
    FFX_OK
}

/// FSR's Halton number (`ffx_fsr3upscaler.cpp` `halton`).
fn halton(index: i32, base: i32) -> f32 {
    let (mut f, mut result) = (1.0f32, 0.0f32);
    let mut current = index;
    while current > 0 {
        f /= base as f32;
        result += f * (current % base) as f32;
        current = (current as f32 / base as f32).floor() as i32;
    }
    result
}

/// NVIDIA DLSS Programming Guide jitter phase count: `ceil(8 * (display / render)^2)`
/// floored at 16 phases so Native/DLAA (`1.0x`) and Ultra Quality (`~0.77x`) maintain
/// full temporal sub-pixel coverage without shimmering.
fn jitter_phase_count(render: u32, display: u32) -> i32 {
    let ratio = display as f32 / render as f32;
    ((8.0f32 * ratio * ratio).ceil() as i32).max(16)
}

/// `ffxQuery(context, description)`: on an FSR context the runtime's
/// answer ([`crate::fsr::query`]), else answered here.
pub extern "system" fn query(context: *mut *mut c_void, desc: *mut u8) -> u32 {
    if desc.is_null() {
        return FFX_PARAMETER;
    }
    // SAFETY: the title's slot, holding what `create_context` wrote.
    let ctx = if context.is_null() { std::ptr::null_mut() } else { unsafe { context.read() } };
    if !ctx.is_null() {
        // SAFETY: made by `create_context`, alive until the title destroys
        // it.
        let ctx = unsafe { &*ctx.cast::<Context>() };
        if let Some(fsr) = &ctx.fsr
            && let Some(code) = crate::fsr::query(fsr, desc)
        {
            let i = match header_type(desc) {
                QUERY_PHASE_COUNT => 0,
                QUERY_JITTER_OFFSET => 1,
                _ => 2,
            };
            QUERIES[i].fetch_add(1, Relaxed);
            return code;
        }
    }
    let desc = desc.cast_const();
    match header_type(desc) {
        QUERY_PHASE_COUNT => {
            QUERIES[0].fetch_add(1, Relaxed);
            let render: u32 = read(desc, 0x10);
            let display: u32 = read(desc, 0x14);
            let out: *mut i32 = read(desc, 0x18);
            if render == 0 || out.is_null() {
                return FFX_PARAMETER;
            }
            // Super Resolution's count ([`jitter_phase_count`]); at least 32
            // where Ray Reconstruction is asked (`crate::rr::jitter_phases`).
            let count = crate::rr::jitter_phases(jitter_phase_count(render, display));
            // SAFETY: the title's out pointer.
            unsafe { out.write(count) };
            FFX_OK
        }
        QUERY_JITTER_OFFSET => {
            QUERIES[1].fetch_add(1, Relaxed);
            let index: i32 = read(desc, 0x10);
            let count: i32 = read(desc, 0x14);
            let (x, y): (*mut f32, *mut f32) = (read(desc, 0x18), read(desc, 0x20));
            if count <= 0 || x.is_null() || y.is_null() {
                return FFX_PARAMETER;
            }
            let i = index.rem_euclid(count) + 1;
            // SAFETY: the title's out pointers.
            unsafe {
                x.write(halton(i, 2) - 0.5);
                y.write(halton(i, 3) - 0.5);
            }
            FFX_OK
        }
        QUERY_GPU_MEMORY => {
            QUERIES[2].fetch_add(1, Relaxed);
            let out: *mut u64 = read(desc, 0x10);
            if out.is_null() {
                return FFX_PARAMETER;
            }
            // SAFETY: `FfxApiEffectMemoryUsage`: total, aliasable.
            unsafe {
                out.write_unaligned(0);
                out.add(1).write_unaligned(0);
            }
            FFX_OK
        }
        other => {
            QUERIES[3].fetch_add(1, Relaxed);
            once_unknown("query", other);
            FFX_UNKNOWN_DESCTYPE
        }
    }
}

fn once_unknown(call: &str, kind: u64) {
    static SAID: AtomicBool = AtomicBool::new(false);
    if !SAID.swap(true, Relaxed) {
        tracing::warn!(call, kind = format_args!("{kind:#x}"), "DLSS: a FidelityFX description of a kind not answered (said once)");
    }
}

fn once_failed(what: &str, result: u32) {
    FAILED.fetch_add(1, Relaxed);
    static SAID: AtomicBool = AtomicBool::new(false);
    if !SAID.swap(true, Relaxed) {
        tracing::error!(
            what,
            result = %result_text(result),
            "DLSS: a call failed; the title's upscaled picture is not written (said once; counted)"
        );
    }
}

/// The perf-quality value for a render-to-output ratio. A size on the
/// title's grid ([`GRID`]) lies a little to either side of its mode's
/// ratio.
fn perf_quality(ratio: f32) -> i32 {
    match ratio {
        r if r >= 0.98 => 5,  // DLAA
        r if r >= 0.65 => 2,  // MaxQuality (0.667)
        r if r >= 0.57 => 1,  // Balanced (0.58)
        r if r >= 0.49 => 0,  // MaxPerf (0.5)
        _ => 3,               // UltraPerformance (0.333)
    }
}

/// Makes a feature of `kind` on `list` for a render size up to `render`
/// (Ray Reconstruction: of `render`, which has no dynamic resolution) and
/// an output of `output`. Err: what NGX refused, and its result.
#[allow(clippy::too_many_arguments)]
fn make_feature(
    ngx: &Ngx,
    ctx: &Context,
    list: *mut c_void,
    render: [u32; 2],
    output: [u32; 2],
    auto_exposure: bool,
    kind: Kind,
) -> Result<Feature, (&'static str, u32)> {
    let _zone = larp_tracy::zone!("upscaler: make the feature");
    let mut params = std::ptr::null_mut();
    // SAFETY: the export; it writes the map's pointer.
    let result = unsafe { (ngx.allocate)(&mut params) };
    if !succeeded(result) || params.is_null() {
        return Err(("allocating a parameter map", result));
    }
    let map = Map { params, layout: ngx.layout };
    let quality = perf_quality(render[0] as f32 / output[0].max(1) as f32);
    let mut flags = 0;
    if ctx.flags & FFX_HDR != 0 {
        flags |= DLSS_IS_HDR;
    }
    if ctx.flags & FFX_DISPLAY_RESOLUTION_MV == 0 {
        flags |= DLSS_MV_LOW_RES;
    }
    if ctx.flags & FFX_MV_JITTERED != 0 {
        flags |= DLSS_MV_JITTERED;
    }
    if ctx.flags & FFX_DEPTH_INVERTED != 0 {
        flags |= DLSS_DEPTH_INVERTED;
    }
    if auto_exposure {
        flags |= DLSS_AUTO_EXPOSURE;
    }
    map.set_u32(c"CreationNodeMask", 1);
    map.set_u32(c"VisibilityNodeMask", 1);
    map.set_u32(c"Width", render[0]);
    map.set_u32(c"Height", render[1]);
    map.set_u32(c"OutWidth", output[0]);
    map.set_u32(c"OutHeight", output[1]);
    map.set_i32(c"PerfQualityValue", quality);
    map.set_i32(c"DLSS.Feature.Create.Flags", flags);
    map.set_i32(c"DLSS.Enable.Output.Subrects", 0);
    map.set_i32(c"FreeMemOnReleaseFeature", 1);
    let (feature_id, preset, hints, name) = match kind {
        Kind::SuperResolution => (
            NGX_FEATURE_SUPER_SAMPLING,
            ngx.preset,
            [
                c"DLSS.Hint.Render.Preset.DLAA",
                c"DLSS.Hint.Render.Preset.Quality",
                c"DLSS.Hint.Render.Preset.Balanced",
                c"DLSS.Hint.Render.Preset.Performance",
                c"DLSS.Hint.Render.Preset.UltraPerformance",
                c"DLSS.Hint.Render.Preset.UltraQuality",
            ],
            "DLSS",
        ),
        Kind::RayReconstruction => {
            // `NGX_D3D12_CREATE_DLSSD_EXT` (`nvsdk_ngx_helpers_dlssd.h`):
            // the unified denoiser, roughness in the normals' alpha, the
            // depth as the hardware wrote it.
            map.set_i32(c"DLSS.Denoise.Mode", RR_DENOISE_UNIFIED);
            map.set_u32(c"DLSS.Roughness.Mode", RR_ROUGHNESS_PACKED);
            map.set_u32(c"DLSS.Use.HW.Depth", 1);
            (
                NGX_FEATURE_RAY_RECONSTRUCTION,
                RR_PRESET_F,
                [
                    c"RayReconstruction.Hint.Render.Preset.DLAA",
                    c"RayReconstruction.Hint.Render.Preset.Quality",
                    c"RayReconstruction.Hint.Render.Preset.Balanced",
                    c"RayReconstruction.Hint.Render.Preset.Performance",
                    c"RayReconstruction.Hint.Render.Preset.UltraPerformance",
                    c"RayReconstruction.Hint.Render.Preset.UltraQuality",
                ],
                "DLSS Ray Reconstruction",
            )
        }
    };
    for hint in hints {
        map.set_u32(hint, preset);
    }
    let mut handle = std::ptr::null_mut();
    // (What the feature takes of the card is in no pool of the account:
    // the system's figures around its making say it.)
    let memory = |when: &str| {
        if let Some(host) = crate::host::host() {
            host.log_video_memory(&format!("right {when} the {name} feature is made"));
        }
    };
    memory("before");
    // SAFETY: an open host list, a map of the core's and its out pointer.
    let result = unsafe { (ngx.create)(list, feature_id, params, &mut handle) };
    memory("after");
    if !succeeded(result) || handle.is_null() {
        // SAFETY: a map from `allocate`.
        unsafe { (ngx.destroy)(params) };
        return Err(("creating the feature", result));
    }
    CREATED.fetch_add(1, Relaxed);
    tracing::info!(
        render = format_args!("{}x{}", render[0], render[1]),
        output = format_args!("{}x{}", output[0], output[1]),
        perf_quality = quality,
        preset = preset_name(preset),
        flags = format_args!("{flags:#x}"),
        "{name}: feature made"
    );
    Ok(Feature {
        handle: handle as usize,
        params: params as usize,
        released: AtomicBool::new(false),
        history: History::default(),
        render,
        output,
        auto_exposure,
    })
}

/// A title resource's host copy, made readable as a draw's shader view is
/// (`draw.rs` `readable`): the title hands its upscaler inputs in a layout
/// shaders read them in.
fn input(list: &crate::host::HostList, resource: This) -> Option<*mut c_void> {
    input_resource(list, resource).map(ID3D12Resource::as_raw)
}

/// As [`input`], the host copy itself (for [`crate::fsr`]).
pub(crate) fn input_resource<'a>(list: &crate::host::HostList, resource: This) -> Option<&'a ID3D12Resource> {
    if resource.is_null() {
        return None;
    }
    let aliased = crate::resource::alias_of(resource).is_some_and(|source| crate::texture::alias(list, resource, source));
    #[cfg(feature = "diagnostics")]
    if !aliased
        && let Some(t) = crate::resource::host_resource(resource)
        && crate::texture::title_written(t)
    {
        crate::texture::used(resource);
    }
    #[cfg(not(feature = "diagnostics"))]
    let _ = aliased;
    crate::list::uses(list, resource, NON_PIXEL_SHADER_RESOURCE);
    crate::resource::host_resource(resource)
}

/// The legacy state NGX reads its inputs in.
const NON_PIXEL_SHADER_RESOURCE: u32 = 0x40;

/// A mask the title names in its dispatch: the resource, the
/// `FfxApiResourceState` it states it in, and which mask it is.
#[derive(Clone, Copy, Debug, PartialEq)]
struct TitleMask {
    resource: This,
    state: u32,
    name: &'static str,
}

/// The title's reactive mask, or its transparency and composition mask where
/// it names no reactive one (`ffxDispatchDescUpscale`'s `reactive` and
/// `transparencyAndComposition`): where its own upscaler was to take the
/// frame over the history, water and what moves on it among them. Given to
/// Ray Reconstruction as its current-frame bias, as Foxhound's beer 0.13.0
/// gives it; without it, a blue edge builds up along what stands in front of
/// water.
fn title_mask(desc: *const u8) -> Option<TitleMask> {
    const STATE: usize = std::mem::offset_of!(crate::ffx::Resource, state);
    [(0xD8, "reactive"), (0x108, "transparency and composition")]
        .into_iter()
        .map(|(at, name)| TitleMask { resource: read::<usize>(desc, at) as This, state: read(desc, at + STATE), name })
        .find(|m| !m.resource.is_null())
}

/// Says once which mask Ray Reconstruction is given (`mask`, as
/// [`title_mask`] found it), whether it was moved for the evaluation, and
/// whether it has a host copy.
fn said_mask(mask: Option<TitleMask>, moved: bool, host_copy: bool) {
    static SAID: AtomicBool = AtomicBool::new(false);
    if SAID.swap(true, Relaxed) {
        return;
    }
    match mask {
        Some(m) => tracing::info!(
            mask = m.name,
            stated = format_args!("{:#x}", m.state),
            moved,
            host_copy,
            "Ray Reconstruction: the title's mask is given as its current-frame bias \
             (DLSS.Input.Bias.Current.Color.Mask) where it has a host copy, as beer 0.13.0 gives it (said once)"
        ),
        None => tracing::info!(
            "Ray Reconstruction: the title names no reactive or transparency and composition mask; no current-frame \
             bias (said once)"
        ),
    }
}

/// The output's host copy: the title hands its upscaler an output in the
/// unordered access layout.
fn output(list: &crate::host::HostList, resource: This) -> Option<*mut c_void> {
    output_resource(list, resource).map(ID3D12Resource::as_raw)
}

/// As [`output`], the host copy itself (for [`crate::fsr`]).
pub(crate) fn output_resource<'a>(list: &crate::host::HostList, resource: This) -> Option<&'a ID3D12Resource> {
    const UNORDERED_ACCESS: u32 = 0x8;
    if resource.is_null() {
        return None;
    }
    crate::list::uses(list, resource, UNORDERED_ACCESS);
    crate::resource::host_resource(resource)
}

/// What the card's time in the feature's making and evaluation goes under
/// (`crate::cardzones`).
pub(crate) const CARD_UPSCALING: &str = "layer: DLSS upscaling";

/// Why Ray Reconstruction is not evaluated once [`begin_shutdown`] was called
/// (Super Resolution is not either).
const CLOSING: &str = "NGX is being shut down";

/// Notes a feature just made, for [`finish_shutdown`].
fn track(feature: &Arc<Feature>) {
    let mut tracked = LIVE_FEATURES.lock().unwrap_or_else(|e| e.into_inner());
    tracked.retain(|w| w.strong_count() > 0);
    tracked.push(Arc::downgrade(feature));
}

/// What every evaluation is given, Super Resolution's or Ray
/// Reconstruction's: the host copies of the title's colour, output, depth
/// and motion vectors, and the dispatch's values.
struct Common {
    color: *mut c_void,
    output: *mut c_void,
    depth: *mut c_void,
    vectors: *mut c_void,
    jitter: [f32; 2],
    scale: [f32; 2],
    render: [u32; 2],
    pre_exposure: f32,
    frame_ms: f32,
}

/// Sets on `map` what every evaluation is given; `exposure`, the exposure
/// texture (Ray Reconstruction takes none: DLSS-RR guide 3.7).
fn set_common(map: &Map, c: &Common, reset: bool, exposure: Option<*mut c_void>) {
    map.set_resource(c"Color", c.color);
    map.set_resource(c"Output", c.output);
    map.set_resource(c"Depth", c.depth);
    map.set_resource(c"MotionVectors", c.vectors);
    map.set_resource(c"ExposureTexture", exposure.unwrap_or(std::ptr::null_mut()));
    map.set_f32(c"Jitter.Offset.X", c.jitter[0]);
    map.set_f32(c"Jitter.Offset.Y", c.jitter[1]);
    map.set_f32(c"MV.Scale.X", if c.scale[0] == 0.0 { 1.0 } else { c.scale[0] });
    map.set_f32(c"MV.Scale.Y", if c.scale[1] == 0.0 { 1.0 } else { c.scale[1] });
    map.set_i32(c"Reset", i32::from(reset));
    map.set_f32(c"Sharpness", 0.0);
    map.set_u32(c"DLSS.Render.Subrect.Dimensions.Width", c.render[0]);
    map.set_u32(c"DLSS.Render.Subrect.Dimensions.Height", c.render[1]);
    map.set_f32(c"DLSS.Pre.Exposure", sanitize_pre_exposure(c.pre_exposure));
    map.set_f32(c"DLSS.Exposure.Scale", 1.0);
    map.set_f32(c"FrameTimeDeltaInMsec", c.frame_ms);
}

/// The resources a Ray Reconstruction evaluation names besides the common
/// ones: the guides made for it, the title's reactive mask ([`title_mask`]),
/// and every one it does not have as null (a null `hit` too), so that
/// nothing an earlier evaluation of the feature's map was given stays
/// bound: NGX keeps a parameter's last value.
#[allow(clippy::too_many_arguments)]
fn rr_resources(
    albedo: *mut c_void,
    specular: *mut c_void,
    normals: *mut c_void,
    hit: *mut c_void,
    responsivity: *mut c_void,
    specular_mv: *mut c_void,
    skin: *mut c_void,
    bias: *mut c_void,
) -> [(&'static std::ffi::CStr, *mut c_void); 13] {
    let none = std::ptr::null_mut();
    [
        (c"DLSS.Input.DiffuseAlbedo", albedo),
        (c"DLSS.Input.SpecularAlbedo", specular),
        (c"GBuffer.Normals", normals),
        // Linear roughness is in the normals' alpha (`DLSS.Roughness.Mode`).
        (c"GBuffer.Roughness", none),
        (c"DLSSD.SpecularHitDistance", hit),
        // The guide pass's, where it could make them (DLSS-RR guide 3.4.8);
        // without them NGX works the motion out from the hit distance and
        // the camera's matrices (3.4.9).
        (c"GBuffer.SpecularMvec", specular_mv),
        // The guide pass's, where asked (`LARP_RR_RESPONSIVITY`; DLSS-RR
        // guide 3.4.14, preset F).
        (c"DLSSD.ResponsivityMask", responsivity),
        // The skin light's change, where the frame drew it (`crate::rr::skin`;
        // Streamline's DLSS-RR programming guide 4.1.12).
        (c"DLSSD.ScreenSpaceSubsurfaceScatteringGuide", skin),
        // The title's reactive mask, where it names one: where its own
        // upscaler was to take the frame over the history (DLSS-RR guide
        // 3.10).
        (c"DLSS.Input.Bias.Current.Color.Mask", bias),
        // Not made by this layer.
        (c"TransparencyMask", none),
        (c"DLSS.DisocclusionMask", none),
        (c"GBuffer.Emissive", none),
        (c"DLSS.TransparencyLayer", none),
    ]
}

/// Ray Reconstruction for this dispatch, on `list`: its guides
/// ([`crate::rr::gather`]), its feature (made here when the sizes change)
/// and its evaluation, given `bias`, the host copy of the title's reactive
/// mask ([`title_mask`]). Ok: evaluated, with whether its history was reset;
/// Err: why Super Resolution upscales this frame instead.
#[allow(clippy::too_many_arguments)]
fn ray_reconstruction(
    ngx: &Ngx,
    ctx: &Context,
    list: &crate::host::HostList,
    state: &mut crate::draw::State,
    common: &Common,
    asked: &crate::rr::Asked,
    upscale: [u32; 2],
    dispatch: u64,
    title_reset: bool,
    bias: Option<*mut c_void>,
) -> Result<bool, String> {
    let render = common.render;
    let sizes = (render, upscale);
    // (The reason stays the same while waiting: it is said when it changes.)
    if rr_retry(ctx.rr.lock().unwrap_or_else(|e| e.into_inner()).refused, sizes, dispatch).is_err() {
        return Err(format!(
            "NGX refused the Ray Reconstruction feature for render {}x{} and output {}x{}; tried again every \
             {RR_RETRY_AFTER} dispatches",
            render[0], render[1], upscale[0], upscale[1]
        ));
    }
    let guides = crate::rr::gather(list, asked);
    // The guide pass may have set heaps, a root signature and a pipeline
    // of ours: the title's next draw sets its own.
    state.after_foreign(list);
    let guides = guides?;
    let raw = list.cmd().as_raw();
    crate::cardzones::own(list, CARD_UPSCALING);
    // The feature for exactly these sizes (Ray Reconstruction has no
    // dynamic resolution: DLSS-RR guide 3.3), made on this list if not yet.
    let (feature, old) = {
        let mut slot = ctx.rr.lock().unwrap_or_else(|e| e.into_inner());
        match slot.feature.as_ref() {
            Some(f) if f.render == render && f.output == upscale => (f.clone(), None),
            _ => {
                let made = {
                    let _held = lock();
                    if SHUTDOWN.load(Acquire) {
                        return Err(CLOSING.to_owned());
                    }
                    make_feature(ngx, ctx, raw, render, upscale, false, Kind::RayReconstruction)
                };
                // NGX's creation recorded into the list, failed or not.
                state.after_foreign(list);
                match made {
                    Ok(made) => {
                        slot.refused = None;
                        let made = Arc::new(made);
                        track(&made);
                        let old = slot.feature.replace(made.clone());
                        (made, old)
                    }
                    Err((what, result)) => {
                        slot.refused = Some((sizes, dispatch));
                        let old = slot.feature.take();
                        drop(slot);
                        drop(old);
                        crate::cardzones::own(list, crate::cardzones::AFTER_UPSCALER);
                        return Err(crate::rr::refused(&format!("{what} for Ray Reconstruction"), result));
                    }
                }
            }
        }
    };
    // The context's share of a feature replaced goes outside the lock.
    drop(old);
    let map = Map { params: feature.params as *mut Params, layout: ngx.layout };
    let raw_of = |r: &ID3D12Resource| r.as_raw();
    let resources = rr_resources(
        raw_of(&guides.albedo),
        raw_of(&guides.specular),
        raw_of(&guides.normals),
        guides.hit.as_ref().map_or(std::ptr::null_mut(), raw_of),
        guides.responsivity.as_ref().map_or(std::ptr::null_mut(), raw_of),
        guides.specular_mv.as_ref().map_or(std::ptr::null_mut(), raw_of),
        guides.skin.as_ref().map_or(std::ptr::null_mut(), raw_of),
        bias.unwrap_or(std::ptr::null_mut()),
    );
    let (result, reset, eval_guard) = {
        let _held = lock();
        if SHUTDOWN.load(Acquire) {
            return Err(CLOSING.to_owned());
        }
        let reset = feature.history.needs_reset(dispatch, title_reset);
        set_common(&map, common, reset, None);
        for (name, resource) in resources {
            map.set_resource(name, resource);
        }
        // Row vectors on the left (DLSS-RR guide 3.4.9); null without a
        // camera, with which there is no hit distance either.
        let (to_view, to_clip) = guides.camera.as_ref().map_or((std::ptr::null(), std::ptr::null()), |c| {
            (c.world_to_view.as_ptr().cast::<c_void>(), c.view_to_clip.as_ptr().cast::<c_void>())
        });
        map.set_pointer(c"WorldToViewMatrix", to_view);
        map.set_pointer(c"ViewToClipMatrix", to_clip);
        let eval_guard = EvalGuard::new();
        // SAFETY: an open host list, a live feature and its map; the
        // matrices outlive the call (NGX reads them in it).
        let result = unsafe { (ngx.evaluate)(raw, feature.handle as *const c_void, map.params, std::ptr::null()) };
        feature.history.evaluated(dispatch, result);
        (result, reset, eval_guard)
    };
    // NGX left the list in a state of its own.
    state.after_foreign(list);
    // The list's run needs the feature and keeps `IN_FLIGHT_EVALS` > 0 until
    // the list has finished executing on the GPU (or is discarded).
    list.hold(Box::new((feature, eval_guard)));
    if !succeeded(result) {
        crate::cardzones::own(list, crate::cardzones::AFTER_UPSCALER);
        return Err(crate::rr::refused("evaluating Ray Reconstruction", result));
    }
    crate::rr::evaluated(&guides, render, upscale);
    Ok(reset)
}

/// `ffxDispatch(context, description)`: on an FSR context the runtime's
/// dispatch ([`crate::fsr::dispatch`]), else DLSS evaluated where the
/// title's list stands.
pub extern "system" fn dispatch(context: *mut *mut c_void, desc: *const u8) -> u32 {
    let _zone = larp_tracy::zone!("upscaler: evaluate");
    if context.is_null() || desc.is_null() {
        return FFX_PARAMETER;
    }
    if header_type(desc) != DISPATCH_UPSCALE {
        once_unknown("dispatch", header_type(desc));
        return FFX_UNKNOWN_DESCTYPE;
    }
    // SAFETY: the title's slot, holding what `create_context` wrote.
    let ctx = unsafe { context.read() };
    if ctx.is_null() {
        return FFX_PARAMETER;
    }
    // SAFETY: made by `create_context`, alive until the title destroys it.
    let ctx = unsafe { &*ctx.cast::<Context>() };
    let title_list = read::<usize>(desc, 0x10) as This;
    // `FfxApiResource`: the resource first, 0x30 bytes each.
    let resource = |offset: usize| read::<usize>(desc, offset) as This;
    let (color, depth, vectors, exposure, out) =
        (resource(0x18), resource(0x48), resource(0x78), resource(0xA8), resource(0x138));
    let mut jitter: [f32; 2] = [read(desc, 0x168), read(desc, 0x16C)];
    if ctx.fsr.is_none() && NGX.get().is_some_and(|ngx| ngx.negate_jitter) {
        jitter = [-jitter[0], -jitter[1]];
    }
    let scale: [f32; 2] = [read(desc, 0x170), read(desc, 0x174)];
    let render: [u32; 2] = [read(desc, 0x178), read(desc, 0x17C)];
    let upscale: [u32; 2] = [read(desc, 0x180), read(desc, 0x184)];
    let frame_ms: f32 = read(desc, 0x190);
    let pre_exposure: f32 = read(desc, 0x194);
    let reset = read::<u8>(desc, 0x198) != 0;
    #[cfg(feature = "diagnostics")]
    {
        // Sample at the same point on successive dispatches, including the
        // samples around a hitch. This is a CPU interval, not GPU frame time.
        use std::time::Instant;
        static LAST: std::sync::Mutex<Option<(usize, Instant)>> = std::sync::Mutex::new(None);
        let id = std::ptr::from_ref(ctx) as usize;
        let delta_us = {
            let mut last = LAST.lock().unwrap_or_else(|e| e.into_inner());
            let now = Instant::now();
            last.replace((id, now))
                .filter(|(previous, _)| *previous == id)
                .map_or(0, |(_, at)| now.duration_since(at).as_micros())
        };
        let mask_state = |off| (!resource(off).is_null()).then(|| read::<u32>(desc, off + 0x28));
        tracing::debug!(target: "larp_gpu::dlss::dispatch", delta_us, frame_ms, reset,
            reactive = ?mask_state(0xD8), composition = ?mask_state(0x108),
            dlss = ctx.fsr.is_none(), "upscale inputs");
    }
    let dispatch_flags: u32 = read(desc, 0x1AC);
    if dispatch_flags != 0 && ctx.fsr.is_none() {
        static SAID: AtomicBool = AtomicBool::new(false);
        if !SAID.swap(true, Relaxed) {
            tracing::warn!(flags = format_args!("{dispatch_flags:#x}"), "DLSS: a dispatch has FidelityFX flags DLSS has no input for (said once)");
        }
    }
    for (i, v) in render.iter().chain(&upscale).enumerate() {
        SIZES[i].store(*v, Relaxed);
    }
    {
        let mut j = JITTER.lock().unwrap_or_else(|e| e.into_inner());
        let j = j.get_or_insert([f32::MAX, f32::MIN, f32::MAX, f32::MIN]);
        *j = [j[0].min(jitter[0]), j[1].max(jitter[0]), j[2].min(jitter[1]), j[3].max(jitter[1])];
    }
    {
        static SAID: AtomicBool = AtomicBool::new(false);
        if !SAID.swap(true, Relaxed) {
            tracing::debug!(
                render = format_args!("{}x{}", render[0], render[1]),
                upscale = format_args!("{}x{}", upscale[0], upscale[1]),
                jitter = format_args!("{} {}", jitter[0], jitter[1]),
                motion_scale = format_args!("{} {}", scale[0], scale[1]),
                frame_ms,
                pre_exposure,
                reset,
                exposure_given = !exposure.is_null(),
                upscaler = if ctx.fsr.is_some() { "FSR" } else { "DLSS" },
                "upscaler: the title's first upscaler dispatch"
            );
        }
    }
    #[cfg(feature = "diagnostics")]
    asked(
        Asked {
            resources: [color, depth, vectors, exposure, out].map(|r| r as usize),
            sizes: [render[0], render[1], upscale[0], upscale[1]],
            reset,
            sound: [pre_exposure.is_finite() && pre_exposure > 0.0, frame_ms.is_finite() && frame_ms > 0.0],
        },
        pre_exposure,
        frame_ms,
    );
    if let Some(fsr) = &ctx.fsr {
        return crate::fsr::dispatch(fsr, ctx.flags, desc, title_list);
    }
    let Some(ngx) = NGX.get() else { return FFX_ERROR };
    let dispatch = ctx.dispatches.fetch_add(1, Relaxed).wrapping_add(1);
    let mut code = FFX_ERROR;
    let mut ran = false;
    let (title_depth, title_vectors) = (depth, vectors);
    // Ray Reconstruction is tried first, where it is asked and can run; Super
    // Resolution where it cannot (`crate::rr`).
    let reconstruct = crate::rr::watching();
    // After a pause its history is of another moment ([`PAUSE_US`]).
    let paused = if reconstruct { pause(&ctx.last_dispatch_us, crate::host::now_us()) } else { None };
    if let Some(gap_us) = paused
        && PAUSES.fetch_add(1, Relaxed) < 8
    {
        tracing::info!(
            dispatch,
            gap_ms = gap_us / 1000,
            "Ray Reconstruction: history restarted, the dispatch before this one came over a second ago (a pause; said \
             8 times at most)"
        );
    }
    // The title's reactive mask, moved for the evaluation where the title
    // states it without the read NGX makes of it, and back after, as FSR's
    // dispatch moves it (`crate::fsr`): outside the list's state, for a
    // title transition may go on in a new host list.
    let named = if reconstruct { title_mask(desc) } else { None };
    let mask = named.filter(|m| crate::resource::host_side(m.resource).is_some());
    let moved = mask
        .filter(|m| m.state & crate::ffx::STATE_COMPUTE_READ == 0)
        .map(|m| (m.resource as usize, crate::fsr::legacy_state(m.state)));
    if let Some((r, from)) = moved {
        crate::barriers::title_transition(title_list, r, u32::MAX, from, NON_PIXEL_SHADER_RESOURCE);
    }
    crate::list::with_state(title_list, |list, state| {
        ran = true;
        let found = (input(list, color), input(list, depth), input(list, vectors), output(list, out));
        let (Some(color), Some(depth), Some(vectors), Some(out)) = found else {
            SKIPPED.fetch_add(1, Relaxed);
            static SAID: AtomicBool = AtomicBool::new(false);
            if !SAID.swap(true, Relaxed) {
                tracing::warn!(
                    colour = found.0.is_some(),
                    depth = found.1.is_some(),
                    motion_vectors = found.2.is_some(),
                    output = found.3.is_some(),
                    "DLSS: a dispatch recorded nothing; a resource the title named has no host copy (false), and the \
                     output keeps what it had (said once; counted)"
                );
            }
            return;
        };
        let exposure = input(list, exposure);
        if exposure.is_none() {
            NO_EXPOSURE.fetch_add(1, Relaxed);
        }
        let raw = list.cmd().as_raw();
        let common = Common { color, output: out, depth, vectors, jitter, scale, render, pre_exposure, frame_ms };
        let planes: [f32; 2] = [read(desc, 0x19C), read(desc, 0x1A0)];
        let fov: f32 = read(desc, 0x1A4);
        // After an evaluation that succeeded, of either feature.
        let finished = |list: &crate::host::HostList, state: &mut crate::draw::State, reset: bool| {
            EVALUATED.fetch_add(1, Relaxed);
            RESETS.fetch_add(u64::from(reset), Relaxed);
            crate::sharpen::record(list, state, out, ctx.flags & FFX_HDR != 0);
            // The frame's depth, motion vectors and camera, for the frame
            // generated at its present.
            crate::dlssfg::dispatched(
                list,
                title_list,
                &crate::dlssfg::Dispatched {
                    depth: title_depth,
                    vectors: title_vectors,
                    render,
                    upscale,
                    vectors_scale: scale,
                    jitter,
                    reset,
                    planes,
                    fov,
                    depth_inverted: ctx.flags & FFX_DEPTH_INVERTED != 0,
                    vectors_jittered: ctx.flags & FFX_MV_JITTERED != 0,
                    vectors_at_output: ctx.flags & FFX_DISPLAY_RESOLUTION_MV != 0,
                },
            );
        };
        if reconstruct {
            let reset = reset || paused.is_some();
            let asked = crate::rr::Asked {
                render,
                upscale,
                hdr: ctx.flags & FFX_HDR != 0,
                depth: title_depth,
                vectors: title_vectors,
                vectors_scale: scale,
                // The projection comes from the title's offsets. A user
                // override of the jitter sent to NGX must not flip them.
                native_jitter: [read(desc, 0x168), read(desc, 0x16C)],
                vectors_jittered: ctx.flags & FFX_MV_JITTERED != 0,
                context: std::ptr::from_ref(&ctx.rr) as usize,
                vectors_at_output: ctx.flags & FFX_DISPLAY_RESOLUTION_MV != 0,
                planes,
                fov,
                depth_inverted: ctx.flags & FFX_DEPTH_INVERTED != 0,
                reset,
            };
            let bias = mask.and_then(|m| input(list, m.resource));
            said_mask(named, moved.is_some(), bias.is_some());
            match ray_reconstruction(ngx, ctx, list, state, &common, &asked, upscale, dispatch, reset, bias) {
                Ok(reset) => {
                    code = FFX_OK;
                    finished(list, state, reset);
                    crate::cardzones::own(list, crate::cardzones::AFTER_UPSCALER);
                    return;
                }
                Err(why) => crate::rr::fell_back(&why),
            }
        } else if crate::rr::mode() != crate::rr::Mode::Off {
            // Given up on, or not there: its feature goes.
            let old = ctx.rr.lock().unwrap_or_else(|e| e.into_inner()).feature.take();
            drop(old);
        }
        let wanted_render = [ctx.max_render[0].max(render[0]), ctx.max_render[1].max(render[1])];
        // The feature for these sizes, made on this list if it is not yet.
        // NGX's creation records into the list (`make_feature`), failed or
        // not: the list's state is NGX's from then on.
        let mut made_here = false;
        let (feature, old) = {
            let mut slot = ctx.feature.lock().unwrap_or_else(|e| e.into_inner());
            let auto_exposure = use_auto_exposure(exposure.is_some(), auto_exposure_override());
            static SEEN: [std::sync::Once; 2] = [const { std::sync::Once::new() }; 2];
            SEEN[usize::from(exposure.is_some())].call_once(|| {
                tracing::info!(texture = exposure.is_some(), auto_exposure, "DLSS: exposure source");
            });
            let fits = slot.as_ref().is_some_and(|f| {
                feature_fits((f.render, f.output, f.auto_exposure), (render, upscale, auto_exposure))
            });
            let asked = (wanted_render, upscale, auto_exposure);
            let mut refused = ctx.refused.lock().unwrap_or_else(|e| e.into_inner());
            if fits {
                (slot.clone(), None)
            } else if *refused == Some(asked) {
                (None, slot.take())
            } else {
                made_here = true;
                crate::cardzones::own(list, CARD_UPSCALING);
                let made = {
                    let _held = lock();
                    if SHUTDOWN.load(Acquire) {
                        None
                    } else {
                        make_feature(ngx, ctx, raw, wanted_render, upscale, auto_exposure, Kind::SuperResolution)
                            .map_err(|(what, result)| once_failed(what, result))
                            .ok()
                    }
                };
                *refused = made.is_none().then_some(asked);
                let feature = made.map(Arc::new);
                if let Some(ref f) = feature {
                    track(f);
                }
                let old = std::mem::replace(&mut *slot, feature.clone());
                (feature, old)
            }
        };
        // The context's share of a feature replaced goes outside the lock.
        drop(old);
        let Some(feature) = feature else {
            if made_here {
                // A failed creation may have set heaps, a root signature or
                // a pipeline of NGX's: the title's next draw sets its own.
                state.after_foreign(list);
                crate::cardzones::own(list, crate::cardzones::AFTER_UPSCALER);
            }
            return;
        };
        crate::cardzones::own(list, "layer: upscaler (DLSS)");
        let map = Map { params: feature.params as *mut Params, layout: ngx.layout };
        crate::cardzones::own(list, CARD_UPSCALING);
        let (result, reset, eval_guard) = {
            let _held = lock();
            if SHUTDOWN.load(Acquire) {
                code = FFX_OK;
                return;
            }
            if feature.history.skipped(dispatch) && !reset {
                // Said for the first few: a release build counts resets nowhere else.
                static SAID: AtomicU64 = AtomicU64::new(0);
                if SAID.fetch_add(1, Relaxed) < 3 {
                    tracing::info!(
                        dispatch,
                        "DLSS: history restarted, the upscaler did not get the dispatch before this one (said 3 times at most)"
                    );
                }
            }
            let reset = feature.history.needs_reset(dispatch, reset);
            set_common(&map, &common, reset, exposure);
            let eval_guard = EvalGuard::new();
            // SAFETY: an open host list, a live feature and its map.
            let result = unsafe { (ngx.evaluate)(raw, feature.handle as *const c_void, map.params, std::ptr::null()) };
            feature.history.evaluated(dispatch, result);
            (result, reset, eval_guard)
        };
        // NGX left the list in a state of its own.
        state.after_foreign(list);
        // The list's run needs the feature and keeps `IN_FLIGHT_EVALS` > 0 until
        // the list has finished executing on the GPU (or is discarded).
        list.hold(Box::new((feature, eval_guard)));
        if succeeded(result) {
            code = FFX_OK;
            finished(list, state, reset);
        } else {
            once_failed("evaluating", result);
        }
        crate::cardzones::own(list, crate::cardzones::AFTER_UPSCALER);
    });
    if let Some((r, from)) = moved {
        crate::barriers::title_transition(title_list, r, u32::MAX, NON_PIXEL_SHADER_RESOURCE, from);
    }
    if !ran {
        SKIPPED.fetch_add(1, Relaxed);
        static SAID: AtomicBool = AtomicBool::new(false);
        if !SAID.swap(true, Relaxed) {
            tracing::warn!(
                list = format_args!("{:#x}", title_list as usize),
                "DLSS: a dispatch recorded nothing; the list the title named has no host list, and the output keeps \
                 what it had (said once; counted)"
            );
        }
    }
    code
}

#[cfg(test)]
mod tests {
    use std::sync::atomic::AtomicU64;

    use super::{
        History, RR_RETRY_AFTER, TitleMask, jitter_phase_count, parse_negate_jitter, parse_preset, pause, preset_name,
        rr_capability, rr_resources, rr_retry, title_mask,
    };

    const NGX_SUCCESS: u32 = 1;
    const NGX_FAIL: u32 = 0xBAD0_0000;

    /// The title's own render size (its two thirds as a float, cut off), put on the grid: whole
    /// tiles at every output, so the sixteenth that its water keeps is as wide as the tiles
    /// counted over the half; never less than the title asks and never past the output.
    #[test]
    fn the_titles_own_render_size_is_whole_tiles() {
        use super::{GRID, own_side};
        let asked = |output: i32| (output as f32 * f32::from_bits(0x3F2A_AAAB)) as i32;
        assert_eq!((asked(2560), own_side(asked(2560), 2560)), (1706, 1712));
        assert_eq!((asked(3440), own_side(asked(3440), 3440)), (2293, 2304));
        // The consoles' own outputs and 1080p stay what the title makes of them.
        for (output, side) in [(3840, 2560), (2160, 1440), (1440, 960), (1920, 1280), (1080, 720)] {
            assert_eq!((asked(output), own_side(asked(output), output)), (side, side));
        }
        for output in 640..=7680 {
            let (a, side) = (asked(output), own_side(asked(output), output));
            assert!(side >= a && side < a + GRID && side <= output, "{output}: {a} to {side}");
            assert_eq!(side % GRID, 0, "{output}");
            assert_eq!(side >> 4, ((side >> 1) + 7) >> 3, "{output}: the mask and the tiles");
            // The largest size is the same two thirds, or on a Series S the output.
            assert!(own_side(output, output) == output);
        }
    }

    #[test]
    fn ray_reconstruction_is_offered_only_with_its_capability_and_model() {
        assert_eq!(rr_capability(Some(1), Some(0), Some(1), || true), Ok(()));
        assert_eq!(rr_capability(Some(1), None, None, || true), Ok(()));
        assert!(rr_capability(Some(1), Some(0), Some(1), || false).unwrap_err().contains("nvngx_dlssd.dll"));
        assert!(rr_capability(Some(1), Some(1), Some(1), || true).unwrap_err().contains("newer driver"));
        for available in [None, Some(0), Some(2)] {
            assert!(rr_capability(available, Some(0), None, || true).is_err(), "{available:?}");
        }
        // The model is looked for only where NGX offers the feature.
        let mut looked = false;
        let _ = rr_capability(Some(0), Some(0), None, || {
            looked = true;
            true
        });
        assert!(!looked);
    }

    #[test]
    fn every_ray_reconstruction_guide_is_named_at_each_evaluation_and_null_where_absent() {
        let [albedo, specular, normals, hit, mask, motion, skin, bias] =
            [1usize, 2, 3, 4, 5, 6, 7, 8].map(|v| v as *mut std::ffi::c_void);
        let none = std::ptr::null_mut();
        let with = rr_resources(albedo, specular, normals, hit, mask, motion, skin, bias);
        let without = rr_resources(albedo, specular, normals, none, none, none, none, none);
        let names: std::collections::HashSet<_> = with.iter().map(|(name, _)| *name).collect();
        assert_eq!(names.len(), with.len(), "a guide named twice");
        assert_eq!(with.map(|(name, _)| name), without.map(|(name, _)| name), "the same guides every time");
        let bound = |r: &[(&'static std::ffi::CStr, *mut std::ffi::c_void)]| -> Vec<&'static str> {
            r.iter().filter(|(_, v)| !v.is_null()).map(|(name, _)| name.to_str().unwrap()).collect()
        };
        let made = ["DLSS.Input.DiffuseAlbedo", "DLSS.Input.SpecularAlbedo", "GBuffer.Normals"];
        assert_eq!(
            bound(&with),
            [
                &made[..],
                &[
                    "DLSSD.SpecularHitDistance",
                    "GBuffer.SpecularMvec",
                    "DLSSD.ResponsivityMask",
                    "DLSSD.ScreenSpaceSubsurfaceScatteringGuide",
                    "DLSS.Input.Bias.Current.Color.Mask",
                ],
            ]
            .concat()
        );
        assert_eq!(bound(&without), made);
        // The mask goes where it is asked, and only there.
        assert_eq!(
            rr_resources(albedo, specular, normals, hit, none, motion, skin, bias).iter().find(|(name, _)| *name == c"DLSSD.ResponsivityMask").map(|(_, v)| v.is_null()),
            Some(true)
        );
        // The specular motion vectors go where the guide pass made them, and
        // only there: else NGX keeps the last frame's.
        let found = |r: &[(&'static std::ffi::CStr, *mut std::ffi::c_void)]| {
            r.iter().find(|(name, _)| *name == c"GBuffer.SpecularMvec").map(|(_, v)| *v)
        };
        assert_eq!(found(&with), Some(motion));
        assert_eq!(found(&rr_resources(albedo, specular, normals, hit, mask, none, skin, bias)), Some(none));
        // Roughness rides in the normals' alpha.
        assert!(with.iter().any(|(name, v)| *name == c"GBuffer.Roughness" && v.is_null()));
    }

    #[test]
    fn the_title_s_reactive_mask_is_taken_before_its_transparency_mask() {
        // `ffxDispatchDescUpscale`: the reactive mask's `FfxApiResource` at
        // 0xD8, the transparency and composition mask's at 0x108, each with
        // its state 0x28 bytes in.
        let mut desc = [0u8; 0x1B0];
        let mut name = |at: usize, resource: usize, state: u32| {
            desc[at..at + 8].copy_from_slice(&resource.to_le_bytes());
            desc[at + 0x28..at + 0x2C].copy_from_slice(&state.to_le_bytes());
        };
        name(0x108, 0x2000, 1 << 1);
        name(0xD8, 0x1000, 1 << 1);
        let reactive = TitleMask { resource: 0x1000 as super::This, state: 1 << 1, name: "reactive" };
        assert_eq!(title_mask(desc.as_ptr()), Some(reactive));
        desc[0xD8..0xE0].fill(0);
        assert_eq!(title_mask(desc.as_ptr()).map(|m| (m.resource as usize, m.name)), Some((0x2000, "transparency and composition")));
        desc[0x108..0x110].fill(0);
        assert_eq!(title_mask(desc.as_ptr()), None);
    }

    #[test]
    fn a_refused_ray_reconstruction_feature_is_tried_again_after_a_while_and_at_once_for_other_sizes() {
        let sizes = ([2640, 1104], [3440, 1440]);
        assert_eq!(rr_retry(None, sizes, 5), Ok(()));
        let refused = Some((sizes, 100));
        assert_eq!(rr_retry(refused, sizes, 100), Err(RR_RETRY_AFTER));
        assert_eq!(rr_retry(refused, sizes, 101), Err(RR_RETRY_AFTER - 1));
        assert_eq!(rr_retry(refused, sizes, 100 + RR_RETRY_AFTER), Ok(()), "not for good");
        assert_eq!(rr_retry(refused, ([1720, 720], [3440, 1440]), 101), Ok(()), "other sizes");
    }

    #[test]
    fn a_dispatch_over_a_second_after_the_last_starts_history_anew() {
        let last = AtomicU64::new(0);
        // The first dispatch has none to follow; a frame later is no pause.
        assert_eq!(pause(&last, 0), None);
        assert_eq!(pause(&last, 16_000), None);
        // Exactly a second is no pause; a microsecond more is.
        assert_eq!(pause(&last, 1_016_000), None);
        assert_eq!(pause(&last, 2_016_001), Some(1_000_001));
        // Only the dispatch after it starts anew.
        assert_eq!(pause(&last, 2_032_001), None);
        // Each context measures its own: a new one has none to follow.
        let other = AtomicU64::new(0);
        assert_eq!(pause(&other, 9_000_000), None);
        assert_eq!(pause(&other, 9_016_000), None);
        // A clock that does not move on is no pause.
        assert_eq!(pause(&last, 2_000_000), None);
    }

    #[test]
    fn negate_jitter_flag_trims_environment_whitespace() {
        assert!(parse_negate_jitter(Some("negate")));
        assert!(parse_negate_jitter(Some(" negate \r\n")));
        assert!(!parse_negate_jitter(None));
        assert!(!parse_negate_jitter(Some("")));
        assert!(!parse_negate_jitter(Some("on")));
        assert!(!parse_negate_jitter(Some("negated")));
    }

    #[test]
    fn negate_jitter_word_ignores_case() {
        assert!(parse_negate_jitter(Some("NEGATE")));
        assert!(parse_negate_jitter(Some(" Negate\r")));
    }

    #[test]
    fn exposure_policy_and_feature_key() {
        use super::{exposure_override, feature_fits, use_auto_exposure};
        assert_eq!(exposure_override(Some("0"), Some("1")), Some(false));
        assert_eq!(exposure_override(Some("auto"), Some("1")), Some(true));
        assert_eq!(exposure_override(None, None), None);
        assert!(use_auto_exposure(false, Some(false)));
        assert!(use_auto_exposure(true, Some(true)));
        assert!(!use_auto_exposure(true, None));
        for made in [false, true] {
            for asked in [false, true] {
                let key = ([1200, 800], [2400, 1600], made);
                assert_eq!(feature_fits(key, ([960, 720], key.1, asked)), made == asked);
                assert!(!feature_fits(key, ([1201, 720], key.1, asked)));
                assert!(!feature_fits(key, (key.0, [1800, 1200], asked)));
            }
        }
    }

    #[test]
    fn a_missed_dispatch_resets_history_once() {
        let history = History::default();
        assert!(history.needs_reset(1, false));
        history.evaluated(1, NGX_SUCCESS);
        assert!(!history.needs_reset(2, false));
        // Dispatch 2 has no host list or input, so NGX never sees it.
        assert!(history.needs_reset(3, false));
        history.evaluated(3, NGX_SUCCESS);
        assert!(!history.needs_reset(4, false));
    }

    #[test]
    fn a_failed_camera_cut_is_retried_on_the_next_evaluation() {
        let history = History::default();
        history.evaluated(1, NGX_SUCCESS);
        assert!(history.needs_reset(2, true));
        history.evaluated(2, NGX_FAIL);
        assert!(history.needs_reset(3, false));
        history.evaluated(3, NGX_FAIL);
        assert!(history.needs_reset(4, false));
        history.evaluated(4, NGX_SUCCESS);
        assert!(!history.needs_reset(5, false));
        assert!(History::default().needs_reset(5, false));
    }

    #[test]
    fn only_a_history_a_dispatch_does_not_follow_counts_as_skipped() {
        let history = History::default();
        // A new feature and one whose evaluation failed have no history to skip from.
        assert!(!history.skipped(1));
        history.evaluated(1, NGX_SUCCESS);
        assert!(!history.skipped(2));
        assert!(history.skipped(3));
        history.evaluated(3, NGX_FAIL);
        assert!(!history.skipped(4));
    }

    #[test]
    fn the_dlss_preset_is_a_letter_or_a_number_ngx_knows_else_refused() {
        // Unset, blank, auto, or default -> 0 (NVIDIA per-mode default).
        for value in [None, Some(""), Some("  "), Some("\t"), Some("auto"), Some("AUTO"), Some("default"), Some(" Default ")] {
            assert_eq!(parse_preset(value), Ok(0), "{value:?}");
        }
        assert_eq!(preset_name(0), "Auto (NVIDIA default)");
        assert_eq!(parse_preset(Some("L")), Ok(12));
        assert_eq!(parse_preset(Some(" k ")), Ok(11));
        assert_eq!(parse_preset(Some("m")), Ok(13));
        assert_eq!(parse_preset(Some("13")), Ok(13));
        assert_eq!(parse_preset(Some("0")), Ok(0));
        assert_eq!(parse_preset(Some("15")), Ok(15));
        // Refused, with the trimmed value for the warning: the caller asks Default (0).
        assert_eq!(parse_preset(Some("Z")), Err("Z"));
        assert_eq!(parse_preset(Some(" z ")), Err("z"));
        assert_eq!(parse_preset(Some("KL")), Err("KL"));
        assert_eq!(parse_preset(Some("16")), Err("16"));
        assert_eq!(parse_preset(Some("99")), Err("99"));
        assert_eq!(parse_preset(Some("-1")), Err("-1"));
        assert_eq!(parse_preset(Some("1.5")), Err("1.5"));
    }

    #[test]
    fn dlss_jitter_phase_count_enforces_16_phase_floor_for_dlaa_and_scales_up() {
        // Native/DLAA (1.0x) and Ultra Quality (~0.77x) stay at >= 16 phases per NVIDIA spec.
        assert_eq!(jitter_phase_count(2560, 2560), 16);
        assert_eq!(jitter_phase_count(1968, 2560), 16);
        // Quality (~0.667x), Balanced (~0.58x), Performance (0.5x), Ultra Perf (~0.333x) scale quadratically.
        assert_eq!(jitter_phase_count(1712, 2560), 18);
        assert_eq!(jitter_phase_count(1488, 2560), 24);
        assert_eq!(jitter_phase_count(1280, 2560), 32);
        assert_eq!(jitter_phase_count(848, 2560), 73);
    }

    #[test]
    fn dlss_pre_exposure_sanitizer_and_auto_exposure_override_are_safe() {
        use super::{parse_auto_exposure_override, sanitize_pre_exposure};
        assert_eq!(sanitize_pre_exposure(0.0), 1.0);
        assert_eq!(sanitize_pre_exposure(-0.5), 1.0);
        assert_eq!(sanitize_pre_exposure(f32::NAN), 1.0);
        assert_eq!(sanitize_pre_exposure(f32::INFINITY), 1.0);
        assert_eq!(sanitize_pre_exposure(0.25), 0.25);
        assert_eq!(sanitize_pre_exposure(2.5), 2.5);

        assert_eq!(parse_auto_exposure_override(None), None);
        assert_eq!(parse_auto_exposure_override(Some("auto")), None);
        assert_eq!(parse_auto_exposure_override(Some("1")), Some(true));
        assert_eq!(parse_auto_exposure_override(Some("on")), Some(true));
        assert_eq!(parse_auto_exposure_override(Some("true")), Some(true));
        assert_eq!(parse_auto_exposure_override(Some("0")), Some(false));
        assert_eq!(parse_auto_exposure_override(Some("off")), Some(false));
        assert_eq!(parse_auto_exposure_override(Some("false")), Some(false));
    }
}

/// Sanitizes title-provided pre-exposure before handing it to DLSS NGX:
/// zero, negative, NaN, and Inf values fall back cleanly to `1.0`.
#[inline]
fn sanitize_pre_exposure(value: f32) -> f32 {
    if value.is_finite() && value > 0.0 { value } else { 1.0 }
}

fn parse_auto_exposure_override(raw: Option<&str>) -> Option<bool> {
    let trimmed = raw?.trim().to_ascii_lowercase();
    match trimmed.as_str() {
        "1" | "on" | "true" | "yes" => Some(true),
        "0" | "off" | "false" | "no" => Some(false),
        _ => None,
    }
}

// Exposure fixes adapted from RicerBoy/DropItLikeItsHot@3cce94856fcf598fb5650cbaab9a08458ea77ba6 (GPL-3.0-or-later).
// Strict feature key after sov87 PR #248, a815f149bc2856a19c74073ac48ca8d6650de193.
type FeatureKey = ([u32; 2], [u32; 2], bool);

fn feature_fits((max, output, auto): FeatureKey, (render, upscale, requested): FeatureKey) -> bool {
    output == upscale && render[0] <= max[0] && render[1] <= max[1] && auto == requested
}

fn use_auto_exposure(texture: bool, value: Option<bool>) -> bool {
    !texture || value.unwrap_or(false)
}

fn exposure_override(dlss: Option<&str>, general: Option<&str>) -> Option<bool> {
    parse_auto_exposure_override(dlss).or_else(|| parse_auto_exposure_override(general))
}

fn auto_exposure_override() -> Option<bool> {
    static OVERRIDE: OnceLock<Option<bool>> = OnceLock::new();
    *OVERRIDE.get_or_init(|| {
        let value = exposure_override(
            std::env::var("LARP_DLSS_AUTO_EXPOSURE").ok().as_deref(),
            std::env::var("LARP_UPSCALER_AUTO_EXPOSURE").ok().as_deref(),
        );
        tracing::info!(?value, "DLSS: auto-exposure override with a title texture (DLSS-specific first)");
        value
    })
}

/// The report's line (diagnostics builds): what was counted since the last.
#[cfg(feature = "diagnostics")]
pub(crate) fn report(frames: f64) {
    if NGX.get().is_none() && !crate::fsr::ready(crate::ffx::Library::Amd) && !crate::fsr::ready(crate::ffx::Library::Ditto) {
        return;
    }
    let per = |v: &AtomicU64| v.swap(0, Relaxed) as f64 / frames;
    let jitter = JITTER.lock().unwrap_or_else(|e| e.into_inner()).take();
    let jitter = jitter.map_or("none".to_owned(), |j| format!("x {:.3}..{:.3}, y {:.3}..{:.3}", j[0], j[1], j[2], j[3]));
    let s: Vec<u32> = SIZES.iter().map(|v| v.load(Relaxed)).collect();
    let pre = PRE_EXPOSURE.lock().unwrap_or_else(|e| e.into_inner()).take();
    let pre = pre.map_or("none".to_owned(), |(p, bad)| format!("{}..{}, {bad} not finite", p[0], p[1]));
    let fsr = crate::fsr::report(frames);
    tracing::debug!(
        "  upscaler (LARP_UPSCALER) per frame: DLSS {:.2} evaluated, {:.2} failed, {:.2} resets, {:.2} dispatches \
         with nothing recorded (no host list or resource), {:.2} without an exposure texture; {fsr}; queries {:.2} \
         phase counts, {:.2} jitters, {:.2} memory, {:.2} other; jitter passed {jitter}; pre-exposure passed {pre}; \
         last render {}x{}, output {}x{}; since the start {} DLSS features made, {} released, {} mode picks answered \
         with FidelityFX",
        per(&EVALUATED),
        per(&FAILED),
        per(&RESETS),
        per(&SKIPPED),
        per(&NO_EXPOSURE),
        per(&QUERIES[0]),
        per(&QUERIES[1]),
        per(&QUERIES[2]),
        per(&QUERIES[3]),
        s[0],
        s[1],
        s[2],
        s[3],
        CREATED.load(Relaxed),
        RELEASED.load(Relaxed),
        FORCED.load(Relaxed),
    );
}

#[cfg(test)]
mod unavailable_status_tests {
    use super::{DEFAULT, DITTO, DLSS, FSR, OWN, OnceLock, unavailable};

    #[test]
    fn unavailable_reports_only_the_selected_runtime_error() {
        let errors = ["ngx", "ffx", "ditto"].map(|s| OnceLock::from(s.to_owned()));
        for (backend, detail) in [(DLSS, "DLSS: ngx."), (FSR, "FSR: ffx."), (DITTO, "DittoSR: ditto.")] {
            let text = unavailable(backend, "none", &errors);
            assert!(text.ends_with(detail), "unexpected text for backend {backend}: {text}");
        }
        for backend in [DEFAULT, OWN, 4] {
            let text = unavailable(backend, "none", &errors);
            assert!(!text.contains("ngx") && !text.contains("ffx") && !text.contains("ditto"), "{text}");
        }
        let empty = unavailable(DLSS, "no hooks", &[OnceLock::new()]);
        assert!(!empty.contains("DLSS:"), "{empty}");
    }
}
