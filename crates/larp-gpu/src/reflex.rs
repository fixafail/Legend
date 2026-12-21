//! Reflex (NVIDIA's low latency mode): the driver holds the title's update
//! thread at the start of a game tick until the card can take the frame that
//! tick makes, so the frame's input is read as late as it can be and no
//! frame waits in the queue behind another.
//!
//! The driver needs two things from an application: a call in which it may
//! sleep, just before a frame's simulation reads its input, and markers that
//! say where a frame's simulation, its submission and its present begin and
//! end, each with the frame's number. The title has neither (a console has
//! no such driver), so the layer gives both from what it knows of the
//! title's frame:
//!
//! - The sleep and the simulation's markers stand around the title's
//!   in-game tick (`larp_game::hooks::Hooks::ingame_tick`), on its update
//!   thread: the tick runs the job graph that reads the pads, updates the
//!   game, then waits for the render thread and builds the frame's draws.
//! - Submission starts at the title's origin event. For Streamline's proxy
//!   it ends with the composition copy. Only the DXGI Present call gets
//!   present markers, after the queue lock and fullscreen recovery. Without
//!   the proxy, keep the original pair around the whole host handoff. In
//!   particular, the NGX pacer may present later on a different thread.
//!
//! A frame's number is given at its tick and has to stand on its present,
//! which another thread makes a tick or two later. It goes there with the
//! frame, by the three places where the title hands a frame on:
//!
//! - The update thread flips the frame heaps once in the tick, when the
//!   render thread has finished the frame before and before it is let into
//!   this one ([`frame_built`]): the tick's number waits there for the
//!   render thread. A number still waiting from an earlier flip is of a
//!   frame the render thread never began.
//! - The render thread begins a frame by posting its token item to the
//!   submit thread ([`frame_posted`], `Hooks::post_frame_token`): the
//!   number joins a queue in the items' order, or with no number waiting
//!   (a frame no tick built: the loading screen) a new one does.
//! - The submit thread runs that item as the origin event and takes the
//!   queue's oldest number; the present that follows carries it.
//!
//! A tick that builds no frame (a change of the game's state) marks a
//! simulation whose number no present takes.
//!
//! The calls are NVAPI's (`nvapi64.dll`): the driver's own on Windows, and
//! under Proton dxvk-nvapi's, which hands them to vkd3d-proton's low latency
//! device (`VK_NV_low_latency2`). dxvk-nvapi numbers the frames anew in the
//! order it first sees each; vkd3d-proton takes the number 0 as none,
//! expects the presents' numbers to rise, and gives each submission the
//! lowest number of a simulation start above the last present's end. Numbers
//! from one counter, first marked at their ticks and presented in the ticks'
//! order, meet all of it; where frames of ticks and frames of none mix (into
//! and out of the loading screen) a present can come out of order, and
//! vkd3d-proton then leaves it without a number.
//!
//! The mode is asked for ([`set`]: off, on, or on with boost, which also
//! holds the card at its highest clock whatever the load) by the layer's
//! settings, at the start and from its menu while the title runs. What is
//! asked for is given to the driver by the title's thread that next comes
//! to a tick, an origin event or a present, so NVAPI is first called where
//! the host device is sure to be there, and is not loaded at all while the
//! mode stays off.

use std::collections::VecDeque;
use std::ffi::c_void;
use std::sync::atomic::{AtomicBool, AtomicU8, AtomicU64, Ordering::Relaxed};
use std::sync::{Mutex, OnceLock, PoisonError};
use std::time::{Duration, Instant};

use windows::core::Interface;

/// NVAPI's functions, by their numbers for `nvapi_QueryInterface`.
const INITIALIZE: u32 = 0x0150_E828;
const SET_SLEEP_MODE: u32 = 0xAC1C_A9E0;
const SLEEP: u32 = 0x852C_D1D2;
const SET_LATENCY_MARKER: u32 = 0xD998_4C05;

/// `NV_SET_SLEEP_MODE_PARAMS_V1`.
#[repr(C)]
struct SleepMode {
    version: u32,
    low_latency: u8,
    boost: u8,
    /// The shortest frame the driver's sleep allows, 0 for no limit.
    minimum_interval_us: u32,
    use_markers: u8,
    use_min_queue_time: u8,
    reserved: [u8; 30],
}

/// `NV_LATENCY_MARKER_PARAMS_V1`.
#[repr(C)]
struct Marker {
    version: u32,
    frame: u64,
    kind: u32,
    reserved0: u64,
    reserved: [u8; 56],
}

const _: () = assert!(size_of::<SleepMode>() == 44 && size_of::<Marker>() == 88);

/// A structure's version word: its size, and version 1 above it.
const fn version<T>() -> u32 {
    size_of::<T>() as u32 | 1 << 16
}

/// `NV_LATENCY_MARKER_TYPE`.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
#[repr(u32)]
enum Kind {
    SimulationStart = 0,
    SimulationEnd = 1,
    SubmitStart = 2,
    SubmitEnd = 3,
    PresentStart = 4,
    PresentEnd = 5,
}

struct Api {
    /// Through Streamline (`crate::slfg`, whose frame generation needs its
    /// Reflex): the NVAPI fields are not used.
    streamline: bool,
    /// The host device (it lives as long as the process), as NVAPI takes it.
    device: usize,
    set_sleep_mode: unsafe extern "C" fn(*mut c_void, *mut SleepMode) -> i32,
    sleep: unsafe extern "C" fn(*mut c_void) -> i32,
    marker: unsafe extern "C" fn(*mut c_void, *mut Marker) -> i32,
}

/// What the driver's low latency mode is asked to be.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
#[repr(u8)]
pub enum Mode {
    Off = 0,
    On = 1,
    /// On, and the card held at its highest clock.
    Boost = 2,
}

/// NVAPI's calls, or why there are none; looked for when the mode is first
/// asked to be on.
static API: OnceLock<Result<Api, String>> = OnceLock::new();
/// The mode asked for, the one last given to the driver (`NONE` before the
/// first), and whether the driver has the mode on.
static WANTED: AtomicU8 = AtomicU8::new(Mode::On as u8);
static GIVEN: AtomicU8 = AtomicU8::new(NONE);
static ACTIVE: AtomicBool = AtomicBool::new(false);
const NONE: u8 = u8::MAX;

/// Asks for `mode`, from any thread at any time.
pub fn set(mode: Mode) {
    WANTED.store(mode as u8, Relaxed);
}

/// For the settings menu: how the mode stands now.
pub fn status() -> String {
    let wanted = wanted_now();
    if GIVEN.load(Relaxed) != wanted {
        return larp_core::i18n::text("status.reflex_next_frame").to_owned();
    }
    match API.get() {
        Some(Err(why)) if wanted != Mode::Off as u8 => larp_core::i18n::format("status.not_there", &[why]),
        _ if wanted != Mode::Off as u8 && !ACTIVE.load(Relaxed) => {
            larp_core::i18n::text("status.reflex_refused").to_owned()
        }
        _ => String::new(),
    }
}

/// The mode the driver runs in now ([`Mode::Off`] where it refused, for the
/// performance panel).
pub(crate) fn running() -> Mode {
    match GIVEN.load(Relaxed) {
        _ if !ACTIVE.load(Relaxed) => Mode::Off,
        given if given == Mode::Boost as u8 => Mode::Boost,
        _ => Mode::On,
    }
}

/// Whether Streamline generates frames now. Loaded alone does not count:
/// the menu can turn frame generation off while the game runs.
fn streamline_generates() -> bool {
    crate::slfg::live() && crate::dlssfg::asked_count() != 0
}

/// The mode asked for; at least on while Streamline generates frames,
/// which needs Reflex.
fn wanted_now() -> u8 {
    let wanted = WANTED.load(Relaxed);
    if wanted == Mode::Off as u8 && streamline_generates() { Mode::On as u8 } else { wanted }
}

/// The calls while the mode is on. A change of what is asked for is given
/// to the driver first.
fn api() -> Option<&'static Api> {
    let wanted = wanted_now();
    if GIVEN.load(Relaxed) != wanted {
        give(wanted);
    }
    if ACTIVE.load(Relaxed) { API.get()?.as_ref().ok() } else { None }
}

/// Gives the mode asked for to the driver: one thread at a time.
#[cold]
fn give(wanted: u8) {
    static GIVING: Mutex<()> = Mutex::new(());
    let _one = GIVING.lock().unwrap_or_else(PoisonError::into_inner);
    if GIVEN.load(Relaxed) == wanted {
        return;
    }
    let on = wanted != Mode::Off as u8;
    // Off with NVAPI never loaded: nothing to tell the driver.
    let api = if on { Some(API.get_or_init(load)) } else { API.get() };
    let active = match api {
        None => false,
        Some(Err(why)) => {
            if on {
                tracing::info!("Reflex: not available: {why}");
            }
            false
        }
        Some(Ok(api)) => {
            let boost = wanted == Mode::Boost as u8;
            let mut mode = SleepMode {
                version: version::<SleepMode>(),
                low_latency: u8::from(on),
                boost: u8::from(boost),
                minimum_interval_us: 0,
                use_markers: 1,
                use_min_queue_time: 0,
                reserved: [0; 30],
            };
            // SAFETY: the host device and a structure of the version it
            // names. The mode is the device's: a swap chain made later
            // takes it.
            let status = if api.streamline {
                crate::slfg::reflex_set(u32::from(on) + u32::from(boost))
            } else {
                unsafe { (api.set_sleep_mode)(api.device as *mut c_void, &mut mode) }
            };
            if status != 0 {
                tracing::warn!(status, "Reflex: NvAPI_D3D_SetSleepMode refused the low latency mode (status -3: the driver has none)");
                false
            } else if on {
                let sleep = sleep_enabled_for(wanted, sleep_override(), streamline_generates());
                if sleep {
                    tracing::info!(
                        boost,
                        pre_tick_sleep = true,
                        "Reflex: low latency mode on; the update thread sleeps before each game tick for as long as the driver says"
                    );
                } else {
                    tracing::info!(
                        boost,
                        pre_tick_sleep = false,
                        "Reflex: low latency mode on (PCL markers active; pre-tick CPU sleep off by default in Mode::On — use Mode::Boost or LARP_REFLEX_SLEEP=1 to enable)"
                    );
                }
                true
            } else {
                tracing::info!("Reflex: low latency mode off");
                false
            }
        }
    };
    // A mode set anew is a new chance for the driver's sleep.
    *sleep_guard() = SleepGuard::default();
    ACTIVE.store(active, Relaxed);
    GIVEN.store(wanted, Relaxed);
}

fn load() -> Result<Api, String> {
    use windows_sys::Win32::System::LibraryLoader::{GetProcAddress, LOAD_LIBRARY_SEARCH_SYSTEM32, LoadLibraryExW};
    let host = crate::host::host().ok_or("no host device")?;
    if crate::slfg::reflex_ready() {
        unsafe extern "C" fn unused_mode(_: *mut c_void, _: *mut SleepMode) -> i32 {
            -1
        }
        unsafe extern "C" fn unused_sleep(_: *mut c_void) -> i32 {
            -1
        }
        unsafe extern "C" fn unused_marker(_: *mut c_void, _: *mut Marker) -> i32 {
            -1
        }
        tracing::info!("Reflex: through Streamline (its frame generation needs Streamline's Reflex and PCL markers)");
        return Ok(Api { streamline: true, device: 0, set_sleep_mode: unused_mode, sleep: unused_sleep, marker: unused_marker });
    }
    let name: Vec<u16> = "nvapi64.dll\0".encode_utf16().collect();
    // The driver's own, from System32 (Proton puts dxvk-nvapi there), and what it needs from
    // there too: the plain search starts in the program's folder, where a mod's `winmm.dll` or
    // `version.dll` would come in through it.
    // SAFETY: a terminated name.
    let module = unsafe { LoadLibraryExW(name.as_ptr(), std::ptr::null_mut(), LOAD_LIBRARY_SEARCH_SYSTEM32) };
    if module.is_null() {
        return Err("no nvapi64.dll: the card's driver is not NVIDIA's".into());
    }
    // SAFETY: a loaded module and a terminated name.
    let query = unsafe { GetProcAddress(module, c"nvapi_QueryInterface".as_ptr().cast()) }
        .ok_or("nvapi64.dll has no nvapi_QueryInterface")?;
    // SAFETY: NVAPI's one export, which takes a function's number and
    // returns the function or null.
    let query: unsafe extern "C" fn(u32) -> *mut c_void = unsafe { std::mem::transmute(query) };
    let find = |id: u32, name: &str| {
        // SAFETY: as above.
        let f = unsafe { query(id) };
        if f.is_null() { Err(format!("NVAPI has no {name}")) } else { Ok(f) }
    };
    // SAFETY: each is NVAPI's function of that number, with its signature
    // from NVAPI's header.
    let (initialize, set_sleep_mode, sleep, marker) = unsafe {
        (
            std::mem::transmute::<*mut c_void, unsafe extern "C" fn() -> i32>(find(INITIALIZE, "NvAPI_Initialize")?),
            std::mem::transmute::<*mut c_void, unsafe extern "C" fn(*mut c_void, *mut SleepMode) -> i32>(find(
                SET_SLEEP_MODE,
                "NvAPI_D3D_SetSleepMode",
            )?),
            std::mem::transmute::<*mut c_void, unsafe extern "C" fn(*mut c_void) -> i32>(find(SLEEP, "NvAPI_D3D_Sleep")?),
            std::mem::transmute::<*mut c_void, unsafe extern "C" fn(*mut c_void, *mut Marker) -> i32>(find(
                SET_LATENCY_MARKER,
                "NvAPI_D3D_SetLatencyMarker",
            )?),
        )
    };
    // SAFETY: NVAPI's initialisation, which takes nothing.
    let status = unsafe { initialize() };
    if status != 0 {
        return Err(format!("NvAPI_Initialize: status {status}"));
    }
    Ok(Api { streamline: false, device: host.device.as_raw() as usize, set_sleep_mode, sleep, marker })
}

/// The counter the frames' numbers come from (the first is 1).
static LAST: AtomicU64 = AtomicU64::new(0);

fn number() -> u64 {
    LAST.fetch_add(1, Relaxed) + 1
}

/// The frame of the tick being run (only the update thread ticks), and the
/// last one whose heaps flipped.
static TICK: AtomicU64 = AtomicU64::new(0);
static FLIPPED: AtomicU64 = AtomicU64::new(0);

/// The frame the update thread has built and the render thread has not
/// begun, 0 for none.
static BUILT: AtomicU64 = AtomicU64::new(0);

/// A frame's number, and whether a tick gave it.
type Frame = (u64, bool);

/// Frames whose token item the render thread has posted and the submit
/// thread has not run, oldest first, and the frame the submit thread is in.
#[derive(Default)]
struct Submitting {
    posted: VecDeque<Frame>,
    current: Option<Frame>,
}

/// The render thread ends a frame only when the submit thread has made the
/// present before last (one present is in flight), so more posted frames
/// than this are of items that did not come to the origin event.
const POSTED: usize = 4;

fn submitting() -> std::sync::MutexGuard<'static, Submitting> {
    static SUBMITTING: OnceLock<Mutex<Submitting>> = OnceLock::new();
    SUBMITTING.get_or_init(Mutex::default).lock().unwrap_or_else(PoisonError::into_inner)
}

/// Since the last line: sleeps, their microseconds and the longest; presents
/// that carried a tick's number and those that carried their own; built
/// frames the render thread did not begin and posted ones the submit thread
/// did not; calls NVAPI refused.
static SLEEPS: AtomicU64 = AtomicU64::new(0);
static SLEPT_US: AtomicU64 = AtomicU64::new(0);
static LONGEST_US: AtomicU64 = AtomicU64::new(0);
static OF_A_TICK: AtomicU64 = AtomicU64::new(0);
static OF_THEIR_OWN: AtomicU64 = AtomicU64::new(0);
static NOT_BEGUN: AtomicU64 = AtomicU64::new(0);
static NOT_RUN: AtomicU64 = AtomicU64::new(0);
static REFUSED: AtomicU64 = AtomicU64::new(0);

fn mark(api: &Api, frame: u64, kind: Kind) {
    if api.streamline {
        if crate::slfg::pcl_marker(frame, kind as u32) != 0 {
            REFUSED.fetch_add(1, Relaxed);
        }
        return;
    }
    let mut marker = Marker { version: version::<Marker>(), frame, kind: kind as u32, reserved0: 0, reserved: [0; 56] };
    // SAFETY: the host device and a structure of the version it names.
    if unsafe { (api.marker)(api.device as *mut c_void, &mut marker) } != 0 {
        REFUSED.fetch_add(1, Relaxed);
    }
}

fn parse_sleep_override(value: Option<&str>) -> Option<bool> {
    match value?.trim().to_ascii_lowercase().as_str() {
        "0" | "off" | "false" | "no" => Some(false),
        "1" | "on" | "true" | "yes" => Some(true),
        _ => None,
    }
}

fn sleep_enabled_for(wanted: u8, env_override: Option<bool>, streamline_generates: bool) -> bool {
    env_override.unwrap_or(wanted == Mode::Boost as u8 || streamline_generates)
}

fn sleep_override() -> Option<bool> {
    static OVERRIDE: OnceLock<Option<bool>> = OnceLock::new();
    *OVERRIDE.get_or_init(|| {
        let parsed = parse_sleep_override(std::env::var("LARP_REFLEX_SLEEP").ok().as_deref());
        if parsed == Some(false) {
            tracing::info!(
                "Reflex: pre-tick CPU sleep disabled (LARP_REFLEX_SLEEP=0); Streamline Reflex & PCL markers remain active for frame generation"
            );
        } else if parsed == Some(true) {
            tracing::info!(
                "Reflex: pre-tick CPU sleep forced on (LARP_REFLEX_SLEEP=1)"
            );
        }
        parsed
    })
}

/// A sleep longer than this is not pacing any more: the driver sleeps for a part of a frame (33 ms
/// was the longest of all our measured runs), and this is the whole of one at 4 fps.
const LONG_SLEEP: Duration = Duration::from_millis(250);
/// So many long sleeps in a row and the driver is taken to hang. One alone, or a few with others
/// between them, also comes of a loading screen or a window being moved.
const LONG_SLEEPS: u32 = 5;

/// Looks after the driver's sleep: where it holds the title's update thread for long again and
/// again, the game is better off without it. (A sleep that never returns cannot be helped here:
/// its thread is in the driver.)
#[derive(Debug, Default, PartialEq, Eq)]
struct SleepGuard {
    /// Long sleeps since the last that was not.
    long: u32,
    /// No sleeps any more, until the mode changes or they are asked for anew.
    given_up: bool,
    /// Whether frame generation was on when the sleeps were last asked for.
    generating: bool,
}

impl SleepGuard {
    /// A sleep of `took` is over. True for the one that has the sleeps given up.
    fn slept(&mut self, took: Duration) -> bool {
        self.long = if took > LONG_SLEEP { self.long + 1 } else { 0 };
        let give_up = !self.given_up && self.long >= LONG_SLEEPS;
        self.given_up |= give_up;
        give_up
    }

    /// Whether the driver may sleep now. Sleeps nobody asks for are over: the next ones are a new
    /// chance. So are those after frame generation (`generating`) was turned on or off: its pacer
    /// sleeps for reasons of its own, and in [`Mode::Boost`], where sleeps are always asked for,
    /// nothing else would tell.
    fn may_sleep(&mut self, asked: bool, generating: bool) -> bool {
        if !asked || generating != self.generating {
            *self = Self { generating, ..Self::default() };
        }
        asked && !self.given_up
    }
}

fn sleep_guard() -> std::sync::MutexGuard<'static, SleepGuard> {
    static GUARD: Mutex<SleepGuard> = Mutex::new(SleepGuard { long: 0, given_up: false, generating: false });
    GUARD.lock().unwrap_or_else(PoisonError::into_inner)
}

/// Whether [`tick_begin`] invokes the driver's pre-tick sleep (`LARP_REFLEX_SLEEP`).
/// By default (`LARP_REFLEX_SLEEP` unset), pre-tick sleep is enabled in
/// [`Mode::Boost`] and while NVIDIA Streamline DLSS-G generates frames (its
/// pacer relies on `slReflexSleep`), and disabled in [`Mode::On`] otherwise,
/// so the multi-stage console pipeline (Update -> Render/Subrender -> Submit/Copy)
/// keeps the GPU fed while all PCL/Reflex markers stay active.
fn sleep_enabled() -> bool {
    sleep_enabled_for(wanted_now(), sleep_override(), streamline_generates())
}

/// The title's update thread is about to run a game tick: the driver's
/// sleep, then the simulation of a new frame begins.
pub fn tick_begin() {
    let Some(api) = api() else { return };
    let frame = number();
    let asked = sleep_enabled();
    // Whichever generator it is: the player turned it on or off.
    if sleep_guard().may_sleep(asked, crate::dlssfg::is_asked()) {
        let _zone = larp_tracy::zone!("Reflex: the driver's sleep before the game tick");
        let before = Instant::now();
        let refused = if api.streamline {
            crate::slfg::reflex_sleep(frame) != 0
        } else {
            // SAFETY: the host device.
            unsafe { (api.sleep)(api.device as *mut c_void) != 0 }
        };
        if refused {
            REFUSED.fetch_add(1, Relaxed);
        }
        let took = before.elapsed();
        slept(took.as_micros() as u64);
        if sleep_guard().slept(took) {
            tracing::warn!(
                through_streamline = api.streamline,
                "Reflex: the driver held the update thread for more than {} ms {LONG_SLEEPS} times in a row (the last \
                 for {:.0} ms); no more sleeps before a game tick until the mode or frame generation changes, the \
                 markers go on",
                LONG_SLEEP.as_millis(),
                took.as_secs_f64() * 1e3,
            );
        }
    }
    TICK.store(frame, Relaxed);
    mark(api, frame, Kind::SimulationStart);
    if api.streamline {
        crate::slfg::sample_ping(frame);
    }
}

/// Counts a sleep before a game tick of `us` microseconds, for [`line`].
fn slept(us: u64) {
    SLEEPS.fetch_add(1, Relaxed);
    SLEPT_US.fetch_add(us, Relaxed);
    LONGEST_US.fetch_max(us, Relaxed);
}

/// The game tick [`tick_begin`] opened has returned.
pub fn tick_end() {
    let frame = TICK.swap(0, Relaxed);
    if frame != 0
        && let Some(api) = api()
    {
        mark(api, frame, Kind::SimulationEnd);
    }
}

/// The update thread flips the frame heaps: the tick it is in has a frame
/// for the render thread. Outside a tick (the title's start and end) and at
/// a tick's second flip, nothing.
pub fn frame_built() {
    let frame = TICK.load(Relaxed);
    if frame != 0 && FLIPPED.swap(frame, Relaxed) != frame && BUILT.swap(frame, Relaxed) != 0 {
        NOT_BEGUN.fetch_add(1, Relaxed);
    }
}

/// The render thread posts a frame's token item, with the token the frame's
/// record has: 0 for a new frame, whose item the submit thread runs as the
/// origin event. A record that has its token is shown again with no origin
/// event; its present takes a number of its own.
pub fn frame_posted(token: u64) {
    let built = BUILT.swap(0, Relaxed);
    if token != 0 {
        NOT_BEGUN.fetch_add(u64::from(built != 0), Relaxed);
        return;
    }
    if !ACTIVE.load(Relaxed) {
        return;
    }
    let frame = if built != 0 { (built, true) } else { (number(), false) };
    let mut submitting = submitting();
    submitting.posted.push_back(frame);
    while submitting.posted.len() > POSTED {
        submitting.posted.pop_front();
        NOT_RUN.fetch_add(1, Relaxed);
    }
}

/// The title's submit thread begins a frame at the origin event: the oldest
/// posted one, or with none posted one of its own.
pub(crate) fn submit_begin() {
    let Some(api) = api() else { return };
    let frame = {
        let mut submitting = submitting();
        let frame = submitting.posted.pop_front().unwrap_or_else(|| (number(), false));
        submitting.current = Some(frame);
        frame.0
    };
    mark(api, frame, Kind::SubmitStart);
}

/// The title presents: the markers of the frame its submission ends with
/// and its present is of ([`Present`]); without the mode, a present with no
/// number that marks nothing. The number is the one Streamline's tags of
/// the frame take ([`presenting`]) from here on: the host's present tags it
/// before the present's start.
pub(crate) fn present_frame() -> Present {
    let frame = if api().is_some() {
        let (frame, ticked) = submitting()
            .current
            .take()
            .unwrap_or_else(|| (number(), false));
        if ticked { &OF_A_TICK } else { &OF_THEIR_OWN }.fetch_add(1, Relaxed);
        PRESENTING.store(frame, Relaxed);
        frame
    } else {
        0
    };
    Present {
        frame,
        step: Step::Submitting,
        sink: to_driver,
    }
}

/// How far a present's markers have come, in NVIDIA's order: the
/// submission's end, then the present's start and its end.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
enum Step {
    /// The submission is open (its start was marked at the origin event).
    Submitting,
    /// Its end is marked: the frame's last list is on the queue.
    Submitted,
    /// The present's start is marked: the swap chain's present is next.
    Presenting,
    /// Nothing is open: the present's end is marked, or there was none.
    Closed,
}

impl Step {
    /// Goes on to `to`, never back, and gives the markers that takes in
    /// their order: none where the present is there or past it already. A
    /// present closed before its start ends its submission and marks no
    /// present: the present's markers are a pair around a present that was
    /// made, and a frame without them is one the driver saw no present of.
    fn advance(&mut self, to: Step) -> &'static [Kind] {
        let marks: &'static [Kind] = match (*self, to) {
            (Step::Submitting, Step::Submitted | Step::Closed) => &[Kind::SubmitEnd],
            (Step::Submitting, Step::Presenting) => &[Kind::SubmitEnd, Kind::PresentStart],
            (Step::Submitted, Step::Presenting) => &[Kind::PresentStart],
            (Step::Presenting, Step::Closed) => &[Kind::PresentEnd],
            _ => &[],
        };
        *self = (*self).max(to);
        marks
    }
}

/// The markers of one present ([`present_frame`]), each where the present
/// gets to it: the submission's end right after the frame's last list is
/// on the queue ([`Present::submitted`]), the present's start right before
/// the swap chain's present ([`Present::presenting`]) and its end right
/// after it ([`Present::presented`]). Each is marked once and in that
/// order: a step after a later one marks nothing, the present's start
/// marks the submission's end first where that is not marked, and the
/// present's end is marked only after its start. Dropped, it closes what
/// is still open: a present's start gets its end, a submission with no
/// present only its end ([`Step::advance`]).
pub(crate) struct Present {
    /// The frame's number; 0 without the mode, and nothing is marked.
    frame: u64,
    step: Step,
    /// Where the markers go: the driver ([`to_driver`]), or a test's list.
    sink: fn(u64, Kind),
}

impl Present {
    /// Decide before composition. Never change ownership of the pair at
    /// resize, fallback or a frame-generation toggle halfway through.
    pub(crate) fn for_proxy(&mut self, proxy: bool) -> Option<&mut Self> {
        if proxy {
            Some(self)
        } else {
            self.presenting();
            None
        }
    }

    pub(crate) fn around<T>(markers: Option<&mut Self>, present: impl FnOnce() -> T) -> T {
        let Some(markers) = markers else { return present() };
        markers.presenting();
        let result = present();
        markers.presented();
        result
    }

    fn go(&mut self, to: Step) {
        let marks = self.step.advance(to);
        if self.frame != 0 {
            for &kind in marks {
                (self.sink)(self.frame, kind);
            }
        }
    }

    /// The frame's last list is on the queue.
    pub(crate) fn submitted(&mut self) {
        self.go(Step::Submitted);
    }

    /// The swap chain's present is next (or the frame is handed to the
    /// layer's own frame generation, which presents it).
    pub(crate) fn presenting(&mut self) {
        self.go(Step::Presenting);
    }

    /// The swap chain's present has returned (or frame generation has
    /// taken the frame).
    pub(crate) fn presented(&mut self) {
        self.go(Step::Closed);
    }
}

impl Drop for Present {
    fn drop(&mut self) {
        self.go(Step::Closed);
    }
}

/// [`mark`] with NVAPI's or Streamline's calls, which a present with a
/// number has: they are there for good once the mode has been on.
fn to_driver(frame: u64, kind: Kind) {
    if let Some(Ok(api)) = API.get() {
        mark(api, frame, kind);
    }
}

/// The number of the frame being presented (0: none, Reflex inactive), for
/// Streamline's tags of it (`crate::slfg`).
static PRESENTING: AtomicU64 = AtomicU64::new(0);

pub(crate) fn presenting() -> u64 {
    if ACTIVE.load(Relaxed) { PRESENTING.load(Relaxed) } else { 0 }
}

/// The log's lines of what was counted since the last, while the mode is
/// on, right after the frame line (`crate::host`'s meter): the sleeps for a
/// release build too, indented as that line's continuation, where there
/// were any (none with `LARP_REFLEX_SLEEP=0` or without a game tick).
pub(crate) fn line() {
    // Taken while the mode is off too: sleeps from before it went off are
    // not of the time since the last line once it is on again.
    let sleeps = SLEEPS.swap(0, Relaxed);
    let slept = SLEPT_US.swap(0, Relaxed);
    let longest = LONGEST_US.swap(0, Relaxed);
    if !ACTIVE.load(Relaxed) {
        return;
    }
    if sleeps != 0 {
        tracing::info!(
            "  Reflex: {} sleeps before a game tick since the last line, {:.1} ms on average, the longest {:.1} ms",
            sleeps,
            slept as f64 / 1e3 / sleeps as f64,
            longest as f64 / 1e3,
        );
    }
    tracing::debug!(
        "Reflex since the last line: {} sleeps before a game tick, {:.1} ms on average, the longest {:.1} ms; presents with a tick's frame number {} and with one of their own {}; built frames the render thread did not begin {} and posted ones the submit thread did not {}; calls refused {}",
        sleeps,
        slept as f64 / 1e3 / sleeps.max(1) as f64,
        longest as f64 / 1e3,
        OF_A_TICK.swap(0, Relaxed),
        OF_THEIR_OWN.swap(0, Relaxed),
        NOT_BEGUN.swap(0, Relaxed),
        NOT_RUN.swap(0, Relaxed),
        REFUSED.swap(0, Relaxed),
    );
}

/// For tests of [`line`] through the frame meter (`crate::host`'s
/// `meter_tests`, under their lock: the mode and the counts are
/// process-wide).
#[cfg(test)]
pub(crate) mod testing {
    use super::{ACTIVE, LONGEST_US, Relaxed, SLEEPS, SLEPT_US};

    /// The mode on, as if the driver had taken it, until dropped; then off
    /// with no sleeps counted.
    pub(crate) struct On;

    impl On {
        pub(crate) fn new() -> Self {
            ACTIVE.store(true, Relaxed);
            On
        }
    }

    impl Drop for On {
        fn drop(&mut self) {
            ACTIVE.store(false, Relaxed);
            for count in [&SLEEPS, &SLEPT_US, &LONGEST_US] {
                count.store(0, Relaxed);
            }
        }
    }

    /// A sleep before a game tick of `us` microseconds, counted as
    /// `tick_begin` counts the driver's.
    pub(crate) fn slept(us: u64) {
        super::slept(us);
    }
}

#[cfg(test)]
mod tests {
    use super::{
        Kind, LONG_SLEEP, LONG_SLEEPS, Mode, Present, SleepGuard, Step, parse_sleep_override,
        sleep_enabled_for,
    };
    use std::cell::RefCell;
    use std::time::Duration;

    thread_local! {
        /// The markers of this thread's test presents, in their order.
        static MARKED: RefCell<Vec<(u64, Kind)>> = const { RefCell::new(Vec::new()) };
    }

    fn record(frame: u64, kind: Kind) {
        MARKED.with(|marked| marked.borrow_mut().push((frame, kind)));
    }

    /// What a present of `frame` marks along `path` and when it is dropped.
    fn marked(frame: u64, path: impl FnOnce(&mut Present)) -> Vec<(u64, Kind)> {
        MARKED.with(|marked| marked.borrow_mut().clear());
        let mut present = Present {
            frame,
            step: Step::Submitting,
            sink: record,
        };
        path(&mut present);
        drop(present);
        MARKED.with(RefCell::take)
    }

    #[test]
    fn only_a_proxy_defers_the_pair_until_dxgi() {
        use Kind::{PresentEnd, PresentStart, SubmitEnd};
        let so_far = || MARKED.with(|m| m.borrow().clone());
        let pair = vec![(3, SubmitEnd), (3, PresentStart)];
        let full = vec![(3, SubmitEnd), (3, PresentStart), (3, PresentEnd)];
        for is_proxy in [false, true] {
            let actual = marked(3, |p| {
                let mut pending = p.for_proxy(is_proxy);
                if let Some(m) = pending.as_deref_mut() {
                    assert!(so_far().is_empty());
                    m.submitted();
                    assert_eq!(so_far(), [(3, SubmitEnd)]);
                } else {
                    assert_eq!(so_far(), pair);
                }
                let hr = Present::around(pending, || {
                    assert_eq!(so_far(), pair);
                    -1
                });
                assert_eq!(hr, -1);
                assert_eq!(so_far(), if is_proxy { full.clone() } else { pair.clone() });
                p.presented();
            });
            assert_eq!(actual, full);
        }
    }

    #[test]
    fn a_present_marks_its_submission_end_then_its_start_and_end_once_each() {
        use Kind::{PresentEnd, PresentStart, SubmitEnd};
        let whole: [(u64, Kind); 3] = [(7, SubmitEnd), (7, PresentStart), (7, PresentEnd)];
        // The host's present: its last list on the queue, the swap chain's present.
        let made = |p: &mut Present| {
            p.submitted();
            p.presenting();
            p.presented();
        };
        assert_eq!(marked(7, made), whole);
        // Each step again, and steps after later ones, mark nothing more.
        assert_eq!(
            marked(7, |p| {
                made(p);
                p.submitted();
                p.presenting();
                p.presented();
            }),
            whole
        );
        // Handed to the layer's frame generation: the present's start with
        // the submission's end before it, then its end.
        assert_eq!(
            marked(7, |p| {
                p.presenting();
                p.presented();
            }),
            whole
        );
        // Frame generation stepped aside: the layer's copy and the swap
        // chain's present within the markers already set.
        assert_eq!(
            marked(7, |p| {
                p.presenting();
                made(p);
            }),
            whole
        );
    }

    #[test]
    fn a_present_given_up_closes_what_it_opened() {
        use Kind::{PresentEnd, PresentStart, SubmitEnd};
        // Given up before its last list (no swap chain, a format it cannot
        // show): the submission's end and no present's markers.
        assert_eq!(marked(3, |_| {}), [(3, SubmitEnd)]);
        // After it, before the swap chain's present: nothing more.
        assert_eq!(marked(3, Present::submitted), [(3, SubmitEnd)]);
        // After the present's start: its end.
        assert_eq!(
            marked(3, Present::presenting),
            [(3, SubmitEnd), (3, PresentStart), (3, PresentEnd)]
        );
        // Never a present's end without its start.
        assert_eq!(marked(3, Present::presented), [(3, SubmitEnd)]);
        assert_eq!(
            marked(3, |p| {
                p.submitted();
                p.presented();
                p.presenting();
            }),
            [(3, SubmitEnd)]
        );
    }

    #[test]
    fn every_path_marks_a_whole_present_or_only_the_submission_end() {
        use Kind::{PresentEnd, PresentStart, SubmitEnd};
        let steps: [fn(&mut Present); 3] =
            [Present::submitted, Present::presenting, Present::presented];
        // Every path of up to five steps, and the drop.
        for length in 0..=5u32 {
            for path in 0..3usize.pow(length) {
                let taken: Vec<usize> = (0..length).map(|i| path / 3usize.pow(i) % 3).collect();
                let marks = marked(5, |p| taken.iter().for_each(|&step| steps[step](p)));
                // The present's start where it came before the present was closed.
                let started = taken
                    .iter()
                    .take_while(|&&step| step != 2)
                    .any(|&step| step == 1);
                let want: &[(u64, Kind)] = if started {
                    &[(5, SubmitEnd), (5, PresentStart), (5, PresentEnd)]
                } else {
                    &[(5, SubmitEnd)]
                };
                assert_eq!(marks, want, "{taken:?}");
            }
        }
    }

    #[test]
    fn without_the_mode_a_present_marks_nothing() {
        assert!(
            marked(0, |p| {
                p.submitted();
                p.presenting();
                p.presented();
            })
            .is_empty()
        );
        assert!(marked(0, Present::presenting).is_empty());
        assert!(marked(0, |_| {}).is_empty());
    }

    #[test]
    fn steps_go_only_forward() {
        let all = [
            Step::Submitting,
            Step::Submitted,
            Step::Presenting,
            Step::Closed,
        ];
        for from in all {
            for to in all {
                let mut step = from;
                let marks = step.advance(to);
                assert_eq!(step, from.max(to));
                assert!(to > from || marks.is_empty(), "{from:?} to {to:?}");
            }
        }
    }

    #[test]
    fn only_a_sleep_that_hangs_again_and_again_is_given_up() {
        let mut guard = SleepGuard::default();
        // Pacing, also that of generated frames and at a low frame rate, for an hour and more.
        for i in 0..500_000u64 {
            assert!(!guard.slept(Duration::from_micros(i % 250_001)));
        }
        assert_eq!(guard, SleepGuard::default());
        // Single long ones, and rows one short of it.
        for _ in 0..100 {
            for _ in 1..LONG_SLEEPS {
                assert!(!guard.slept(Duration::from_secs(2)));
            }
            assert!(!guard.slept(LONG_SLEEP), "the limit itself is not over it");
            assert!(!guard.given_up);
        }
        // A row of them: given up, and said once.
        let said: Vec<bool> = (0..LONG_SLEEPS + 2).map(|_| guard.slept(Duration::from_millis(251))).collect();
        assert_eq!(said.iter().position(|&s| s), Some(LONG_SLEEPS as usize - 1));
        assert_eq!(said.iter().filter(|&&s| s).count(), 1);
        assert!(guard.given_up);
        // A short one after it changes nothing; a change of the mode (`give`) starts anew.
        assert!(!guard.slept(Duration::ZERO) && guard.given_up);
        guard = SleepGuard::default();
        assert!(!guard.slept(Duration::from_secs(1)) && !guard.given_up);
    }

    #[test]
    fn sleeps_asked_for_anew_are_a_new_chance() {
        let mut guard = SleepGuard::default();
        assert!(guard.may_sleep(true, true) && !guard.may_sleep(false, true));
        let hang = |guard: &mut SleepGuard, generating| {
            for _ in 0..LONG_SLEEPS {
                assert!(guard.may_sleep(true, generating));
                guard.slept(Duration::from_secs(1));
            }
            assert!(!guard.may_sleep(true, generating) && !guard.may_sleep(true, generating), "for as long as they are asked for");
        };
        // Frame generation in the mode On: off, nobody asks for them.
        hang(&mut guard, true);
        assert!(!guard.may_sleep(false, false));
        assert!(guard.may_sleep(true, true));
        // In Boost they are asked for all the time: turning it off is a new chance, turning it on again too.
        hang(&mut guard, true);
        assert!(guard.may_sleep(true, false));
        hang(&mut guard, false);
        assert!(guard.may_sleep(true, true));
        // The row of long ones begins anew with it.
        for _ in 1..LONG_SLEEPS {
            assert!(!guard.slept(Duration::from_secs(1)));
        }
        assert!(guard.may_sleep(true, false));
        assert!(!guard.slept(Duration::from_secs(1)) && guard.may_sleep(true, false));
    }

    #[test]
    fn reflex_sleep_defaults_off_in_on_mode_on_in_boost_and_honors_override() {
        assert_eq!(parse_sleep_override(None), None);
        assert_eq!(parse_sleep_override(Some("")), None);
        assert_eq!(parse_sleep_override(Some("1")), Some(true));
        assert_eq!(parse_sleep_override(Some("true")), Some(true));
        assert_eq!(parse_sleep_override(Some("ON")), Some(true));
        assert_eq!(parse_sleep_override(Some("0")), Some(false));
        assert_eq!(parse_sleep_override(Some("off")), Some(false));
        assert_eq!(parse_sleep_override(Some("FALSE")), Some(false));
        assert_eq!(parse_sleep_override(Some(" no ")), Some(false));

        // Default (unset): sleep off in Mode::On without generated frames, on in Mode::Boost;
        // Streamline DLSS-G keeps slReflexSleep in Mode::On while it generates frames.
        assert!(!sleep_enabled_for(Mode::On as u8, None, false));
        assert!(sleep_enabled_for(Mode::Boost as u8, None, false));
        assert!(!sleep_enabled_for(Mode::Off as u8, None, false));
        assert!(sleep_enabled_for(Mode::On as u8, None, true));

        // Explicit env overrides take precedence over mode and Streamline.
        assert!(sleep_enabled_for(Mode::On as u8, Some(true), false));
        assert!(!sleep_enabled_for(Mode::Boost as u8, Some(false), false));
        assert!(!sleep_enabled_for(Mode::On as u8, Some(false), true));
    }
}
