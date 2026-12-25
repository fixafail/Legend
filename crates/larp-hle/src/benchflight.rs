// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Deterministic script-driven flythrough & scouting benchmark hook
//! (`LARP_BENCH_FLIGHT=<route-file>` / `LARP_BENCH_SCOUT=1`) for build 1.0.2.1
//! (RVAs from preferred base `0x140000000`).
//!
//! The frame hook is shared with the explicit `LARP_DISABLE_DOF` option.
//! No detour is installed when all three options are off.
//!
//! ## Binary-verified hook mechanism (Ghidra `game_scarlett_master.exe`)
//! Hooks `camManager::CommitRenderedFrame(camFrame *rcx)` at `title + 0x00F5_1CB0`
//! (`FUN_140f51cb0`, single caller `FUN_140c6c630`), called once per game tick on
//! the camera update thread:
//! - `+0x00..+0x2F`: orthonormal right-handed Z-up basis (`Right`, `Forward`, `Up`, 16 B each)
//! - `+0x30..+0x3F`: 32 m sector-packed world position `[lx, ly, lz, (sy<<16)|(sx&0xffff)]`
//! - `+0x50`: vertical FOV in degrees (clamped `[1.0, 130.0]`)
//! - `+0xA4`: `u16` frame flags (`0x0001` = native `CFocusEntityMgr::SetPosAndVel` via
//!   `FUN_140f52230` -> `FUN_14275ff60`; `0x000C` = position/orientation cut reset)
//!
//! The flight overrides a rendered camera and requests a streaming focus.
//! Neither moves the player entity. Camera-dependent rendering and player-
//! dependent simulation can therefore see different parts of the world.
//! In gameplay mode the title owns the camera, simulation and environment.
//! Measurement starts after the gameplay director settles. Controller inputs
//! come through GameInput and movement is measured on the local player.
//! In play mode the player is set down once at `spawn` and the title is
//! then left alone: no camera, no measurement, no exit.

#[cfg(feature = "diagnostics")]
pub mod diagnostics;
mod gameplay;
mod observation;
mod play;
mod player_flight;

use std::cell::RefCell;
use std::io::Write as _;
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, AtomicUsize, Ordering};
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};

use larp_loader::callhook::{self, Regs};

const PREFERRED: usize = 0x1_4000_0000;
const COMMIT_RENDERED_FRAME: usize = 0x00F5_1CB0;
const COMMIT_PROLOGUE: [u8; 9] = [0x56, 0x57, 0x48, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00];

// Menu and startup hooks for build 1.0.2.1.
const IIS_PAGE_UPDATE: usize = 0x027E_D280;
const IIS_PAGE_PROLOGUE: [u8; 8] = [0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28];
const IIS_FLOW_EVENT_OFF: usize = 0x18;
const IIS_CAN_CONTINUE_OFF: usize = 0x60;
const IIS_PROMPT_VISIBLE_OFF: usize = 0x63;
const IIS_USER_XUID_OFF: usize = 0x78;
const IIS_PICKER_OPEN_OFF: usize = 0x80;
const IIS_INIT_PENDING_OFF: usize = 0x81;
const IIS_INIT_READY_OFF: usize = 0x82;
const IIS_FLOW_EVENT_CONFIRM_ACCOUNT: u32 = 0x3CCA_F19B;

// Binary-verified build 1.0.2.1 `ioGameInputDeviceManager` auto-assign hook:
// binds unassigned virtual KB+M & physical pads to local Slot 0 immediately so
// hands-off IIS confirm never triggers the console "Controller disconnected" screen.
const GI_ASSIGN_UNASSIGNED: usize = 0x006A_EB00;
const GI_ASSIGN_PROLOGUE: [u8; 10] = [0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x70, 0x48, 0x89, 0xCE];
const GI_ENTRY_IS_VALID: usize = 0x006A_EC10;
const GI_ENTRY_IS_VALID_PROLOGUE: [u8; 7] = [0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20];
const GI_ENTRY_COPY: usize = 0x0221_1310;
const GI_ENTRY_COPY_PROLOGUE: [u8; 9] = [0x56, 0x48, 0x83, 0xEC, 0x20, 0xC5, 0xFC, 0x10, 0x02];
const GI_REMOVE_DEVICE: usize = 0x0221_1520;
const GI_REMOVE_PROLOGUE: [u8; 9] = [0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x28];
const GI_SLOT_ADD_DEVICE: usize = 0x0221_15F0;
const GI_SLOT_ADD_PROLOGUE: [u8; 9] = [0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xD7];
const GI_MGR_SLOT0_OFF: usize = 0x028;
const GI_MGR_SLOT0_COUNT_OFF: usize = 0x04C;
const GI_MGR_UNASSIGNED_COUNT_OFF: usize = 0x564;
const GI_MGR_UNASSIGNED_DATA_OFF: usize = 0x568;
const GI_ENTRY_SIZE: usize = 0x48;
const GI_ENTRY_COM_PTR_OFF: usize = 0x20;
const GI_MAX_UNASSIGNED_SCAN: u32 = 32;
const COM_RELEASE_VTABLE_SLOT: usize = 0x10 / 8;

const SCR_THREAD_UPDATE_ALL: usize = 0x03DE_C110;
const SCR_THREAD_UPDATE_ALL_PROLOGUE: [u8; 14] = [
    0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0xA0, 0x00, 0x00, 0x00,
];
const ACTIVE_SCR_THREADS_ARRAY: usize = 0x09DF_7858;
const ACTIVE_SCR_THREADS_COUNT: usize = 0x09DF_7860;
const SCR_THREAD_NAME_HASH_OFF: usize = 0x2B8;
const SCR_THREAD_STATE_OFF: usize = 0x344;
const SCR_THREAD_ID_OFF: usize = 0x348;
const SCR_THREAD_VTABLE_KILL_SLOT: usize = 0x50 / 8;
const SCR_THREAD_MAX_COUNT: u16 = 1024;

const STORY000_START_CONTENT_MODE: usize = 0x02AF_E990;
const STORY000_PROLOGUE: [u8; 8] = [0x56, 0x53, 0x48, 0x83, 0xEC, 0x38, 0xB0, 0x08];
const STORY000_MODE_HASH: u32 = 0x1DE0_5EB0;

// Script identity comes from the running thread, not the content-mode hash.
const STORY000_THREAD: u32 = 0x5b5e_effe;
// Observed alongside Story000. Leaving this one running continues the
// introduction, leaving only Story000 running restarts it. No name assumed.
const INTRO_THREAD: u32 = 0x72e7_3a29;

const IS_SCREEN_FADED_OUT_IMPL: usize = 0x0208_DB70;
const IS_SCREEN_FADED_OUT_BYTES: [u8; 5] = [0xE9, 0x7B, 0x87, 0xEF, 0x02];
const RENDER_SCRIPT_CAMS_IMPL: usize = 0x05B7_EB50;
const RENDER_SCRIPT_CAMS_BYTES: [u8; 10] = [0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x40];

const UI_FRONTEND_ACTIVE: usize = 0x0984_8C01;
const USER_PAUSE: usize = 0x0ABB_E2E0;
const MENU_PAUSE: usize = 0x0ABB_E2E1;
const SYS_PAUSE: usize = 0x0744_6278;
const LOCAL_PLAYER: usize = 0x0AB5_6E38;
const CLOCK_HMSMS: usize = 0x0AB5_CDD0;
// Binary-verified build 1.0.2.1 `CClock` & `CWeather` RVAs (ImageBase = 0x140000000).
// Note: never invoke `CLOCK::PAUSE_CLOCK` (`0x03CE_0480`) outside a `GtaThread` (NULL+0x123 deref);
// writing `CClock::ms_bScriptPaused` (`0x092E_0031 = 1`) directly matches the cutscene controller.
const CLOCK_SET_TIME_IMPL: usize = 0x01AB_9B20;
const CLOCK_SET_TIME_PROLOGUE: [u8; 15] = [
    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x50, 0xC5, 0xFC, 0x10, 0x05, 0x91, 0x32, 0x0A, 0x09,
];
const CLOCK_TIME_CHANGED_THIS_FRAME: usize = 0x092E_0030;
const CLOCK_SCRIPT_PAUSED: usize = 0x092E_0031;

const WEATHER_NUM_TYPES: usize = 0x0AB4_5E80;
const WEATHER_PREV_TYPE_IDX: usize = 0x0AB4_6190;
const WEATHER_NEXT_TYPE_IDX: usize = 0x0AB4_6194;
const WEATHER_FORCED_TYPE_IDX: usize = 0x0AB4_61CC;
const WEATHER_FROZEN: usize = 0x0AB4_61D0;
const WEATHER_PUDDLE_CLAMPED: usize = 0x0AB4_6230;
const WEATHER_WETNESS_OVERRIDE: usize = 0x0AB4_6410;
const WEATHER_PUDDLE_OVERRIDE: usize = 0x0AB4_6414;
const WEATHER_FIND_TYPE_INDEX_IMPL: usize = 0x01CD_5210;
const WEATHER_FIND_TYPE_INDEX_PROLOGUE: [u8; 11] = [
    0x8B, 0x05, 0xBE, 0x0C, 0xE7, 0x08, 0x48, 0x85, 0xC0, 0x74, 0x1D,
];
const SET_WEATHER_TYPE_IMPL: usize = 0x03E9_50F0;
const SET_WEATHER_TYPE_PROLOGUE: [u8; 15] = [
    0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x89, 0xCD, 0xB1, 0x01, 0x44, 0x89, 0xCF,
];
// Binary-verified build 1.0.2.1 `CDepthOfField` manager global pointer (`DAT_149e24e70`)
// and its runtime mode enum (`+0x1B8`, 0 = Off; checked in `FUN_140983660`,
// `FUN_141fb3c60`, `FUN_1428fe780`, `FUN_1432a2cd0`, `FUN_1445129c0`).
const DOF_MGR_PTR: usize = 0x09E2_4E70;
const DOF_MGR_MODE_OFF: usize = 0x1B8;

const SECTOR_SIZE: f32 = 32.0;
const FLAG_USE_CAMERA_AS_FOCUS: u16 = 0x0001;
const FLAG_CUT_MASK: u16 = 0x000C;
const FLAG_SHALLOW_DOF: u16 = 0x0020;

const WORLD_SETTLE_SECS: f64 = 1.5;
const FINISH_FLUSH_SECS: f64 = 2.0;
const CUT_TICKS: u32 = 3;

static BASE: AtomicUsize = AtomicUsize::new(0);
static WAITING_FOR_WORLD: AtomicBool = AtomicBool::new(false);
static MENU_AUTO_CONTINUE: AtomicBool = AtomicBool::new(false);
static SKIP_CUTSCENES: AtomicBool = AtomicBool::new(false);
static WORLD_VISIBLE: AtomicBool = AtomicBool::new(false);
static WORLD_CLEAN: AtomicBool = AtomicBool::new(false);
static SCR_THREAD_AFTER: AtomicUsize = AtomicUsize::new(0);
static HAS_FADE_CHECK: AtomicBool = AtomicBool::new(false);
static HAS_RENDER_SCRIPT_CAMS: AtomicBool = AtomicBool::new(false);
static SCR_HOOK_ACTIVE: AtomicBool = AtomicBool::new(false);
static STORY_THREADS_KILLED: AtomicU64 = AtomicU64::new(0);
static STORY_MODES_BLOCKED: AtomicU64 = AtomicU64::new(0);
static IIS_CONFIRMS: AtomicU64 = AtomicU64::new(0);
static GI_DEVICES_ASSIGNED: AtomicU64 = AtomicU64::new(0);
static IIS_COOLDOWN: AtomicU32 = AtomicU32::new(0);
static CLEAN_TICKS: AtomicU32 = AtomicU32::new(0);
static POST_KILL_CLEANUP_TICKS: AtomicU32 = AtomicU32::new(0);
static FORCE_DOF_OFF: AtomicBool = AtomicBool::new(false);
static DOF_DISABLED_LOGGED: AtomicBool = AtomicBool::new(false);
static HAS_CLOCK_SET_TIME: AtomicBool = AtomicBool::new(false);
static HAS_WEATHER_NATIVES: AtomicBool = AtomicBool::new(false);
static CLOCK_LOCK_HM: AtomicU32 = AtomicU32::new(u32::MAX);
/// A time of day to set once, the clock running on from it (play mode).
static CLOCK_START_HM: AtomicU32 = AtomicU32::new(u32::MAX);
static WEATHER_LOCK_HASH: AtomicU32 = AtomicU32::new(0);
static WEATHER_LOCK_DRY: AtomicBool = AtomicBool::new(false);
static WEATHER_LOCK_NAME: OnceLock<String> = OnceLock::new();
static CLOCK_LOCK_LOGGED: AtomicBool = AtomicBool::new(false);
static WEATHER_LOCK_LOGGED: AtomicBool = AtomicBool::new(false);
static WEATHER_INVALID_LOGGED: AtomicBool = AtomicBool::new(false);

thread_local! {
    static SCR_THREAD_CALLS: RefCell<Vec<u64>> = const { RefCell::new(Vec::new()) };
    static IN_SCR_AFTER: RefCell<bool> = const { RefCell::new(false) };
}

static ENGINE: OnceLock<Mutex<BenchEngine>> = OnceLock::new();
static MEASUREMENT: OnceLock<InputClock> = OnceLock::new();
static MEASURING: AtomicBool = AtomicBool::new(false);

/// Player flights publish each accepted camera time. Extrapolating from the
/// last tick could fire an input during a pause or the part of a long frame
/// that the camera will never advance through.
struct InputClock {
    started: Instant,
    player_ns: Option<AtomicU64>,
}

impl InputClock {
    fn new(started: Instant, player_flight: bool) -> Self {
        Self {
            started,
            player_ns: player_flight.then(|| AtomicU64::new(0)),
        }
    }

    fn publish(&self, t: Duration) {
        if let Some(ns) = &self.player_ns {
            let value = u64::try_from(t.as_nanos()).unwrap_or(u64::MAX);
            ns.store(value, Ordering::Release);
        }
    }

    fn elapsed(&self, now: Instant) -> Option<Duration> {
        let wall = now.checked_duration_since(self.started)?;
        Some(match &self.player_ns {
            Some(ns) => Duration::from_nanos(ns.load(Ordering::Acquire)),
            None => wall,
        })
    }
}

/// A route is run once per process. The pad poller must never lock the camera.
pub(crate) fn elapsed(now: Instant) -> Option<Duration> {
    if !MEASURING.load(Ordering::Acquire) {
        return None;
    }
    MEASUREMENT.get()?.elapsed(now)
}

fn begin_measurement(now: Instant, player_flight: bool) {
    larp_gpu::capture::bench_start();
    let _ = MEASUREMENT.set(InputClock::new(now, player_flight));
    MEASURING.store(true, Ordering::Release);
}

#[derive(Clone, Copy, Debug, PartialEq)]
pub struct Vec3 {
    pub x: f32,
    pub y: f32,
    pub z: f32,
}

impl Vec3 {
    pub const fn new(x: f32, y: f32, z: f32) -> Self {
        Self { x, y, z }
    }

    pub fn is_finite(self) -> bool {
        self.x.is_finite() && self.y.is_finite() && self.z.is_finite()
    }

    pub fn add(self, o: Self) -> Self {
        Self::new(self.x + o.x, self.y + o.y, self.z + o.z)
    }

    pub fn sub(self, o: Self) -> Self {
        Self::new(self.x - o.x, self.y - o.y, self.z - o.z)
    }

    pub fn scale(self, s: f32) -> Self {
        Self::new(self.x * s, self.y * s, self.z * s)
    }

    pub fn dot(self, o: Self) -> f32 {
        self.x * o.x + self.y * o.y + self.z * o.z
    }

    pub fn cross(self, o: Self) -> Self {
        Self::new(
            self.y * o.z - self.z * o.y,
            self.z * o.x - self.x * o.z,
            self.x * o.y - self.y * o.x,
        )
    }

    pub fn len(self) -> f32 {
        self.dot(self).sqrt()
    }

    pub fn dist(self, o: Self) -> f32 {
        self.sub(o).len()
    }

    pub fn normalize(self) -> Option<Self> {
        let l = self.len();
        if l > 1e-6 && l.is_finite() {
            Some(self.scale(1.0 / l))
        } else {
            None
        }
    }
}

/// Packs absolute world coordinates into RAGE 9's 32 m sector-relative `Vec3V`.
/// Exact inverse of `FUN_144fa32f0` / `FUN_140a81940` (`vroundps(..., 3)` trunc).
pub fn pack_world_pos(p: Vec3) -> [f32; 4] {
    let sx = (p.x / SECTOR_SIZE).trunc().clamp(f32::from(i16::MIN), f32::from(i16::MAX)) as i16;
    let sy = (p.y / SECTOR_SIZE).trunc().clamp(f32::from(i16::MIN), f32::from(i16::MAX)) as i16;
    let lx = p.x - f32::from(sx) * SECTOR_SIZE;
    let ly = p.y - f32::from(sy) * SECTOR_SIZE;
    let w_bits = u32::from(sx as u16) | (u32::from(sy as u16) << 16);
    [lx, ly, p.z, f32::from_bits(w_bits)]
}

/// Unpacks RAGE 9's 32 m sector-relative `Vec3V` into absolute world meters.
pub fn unpack_world_pos(raw: [f32; 4]) -> Vec3 {
    let w_bits = raw[3].to_bits();
    let sx = (w_bits & 0xFFFF) as u16 as i16;
    let sy = (w_bits >> 16) as u16 as i16;
    Vec3::new(
        f32::from(sx) * SECTOR_SIZE + raw[0],
        f32::from(sy) * SECTOR_SIZE + raw[1],
        raw[2],
    )
}

/// Builds an orthonormal right-handed Z-up camera basis `(Right, Forward, Up)`
/// from a target forward direction, keeping horizon level (`roll = 0`).
/// Satisfies `Right x Forward = Up` and `Forward x Up = Right` as validated by
/// `camFrame::CloneFrom` (`FUN_1453af8b0`).
pub fn build_basis(forward_hint: Vec3) -> (Vec3, Vec3, Vec3) {
    let fwd = forward_hint.normalize().unwrap_or(Vec3::new(0.0, 1.0, 0.0));
    let world_up = Vec3::new(0.0, 0.0, 1.0);
    let right = fwd
        .cross(world_up)
        .normalize()
        .unwrap_or(Vec3::new(1.0, 0.0, 0.0));
    let up = right
        .cross(fwd)
        .normalize()
        .unwrap_or(world_up);
    (right, fwd, up)
}

/// Direction unit vector from RAGE heading (`0 = +Y North`, `+90° = -X West`,
/// `-90° = +X East`) and pitch (`+` up, `-` down) in degrees.
pub fn dir_from_yaw_pitch_deg(yaw_deg: f32, pitch_deg: f32) -> Vec3 {
    let yaw = yaw_deg.to_radians();
    let pitch = pitch_deg.clamp(-85.0, 85.0).to_radians();
    let cp = pitch.cos();
    Vec3::new(-yaw.sin() * cp, yaw.cos() * cp, pitch.sin())
}

/// Applies pitch tilt (degrees) to a horizontal forward direction while
/// keeping azimuth identical.
pub fn apply_pitch_deg(dir: Vec3, pitch_deg: f32) -> Vec3 {
    let horiz = Vec3::new(dir.x, dir.y, 0.0)
        .normalize()
        .unwrap_or(Vec3::new(0.0, 1.0, 0.0));
    let pitch = pitch_deg.clamp(-85.0, 85.0).to_radians();
    let cp = pitch.cos();
    Vec3::new(horiz.x * cp, horiz.y * cp, pitch.sin())
}

#[derive(Clone, Debug)]
pub struct Waypoint {
    pub pos: Vec3,
    pub look_at: Option<Vec3>,
}

#[derive(Clone, Debug)]
pub struct HoverSpot {
    pub label: String,
    pub pos: Vec3,
    pub yaw_deg: f32,
    pub pitch_deg: f32,
    pub dwell_s: f64,
}

impl HoverSpot {
    fn same_view(&self, other: &Self) -> bool {
        (self.pos, self.yaw_deg, self.pitch_deg) == (other.pos, other.yaw_deg, other.pitch_deg)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum NativeMode {
    Walk,
    Orbit,
    Play,
}

#[derive(Clone, Debug)]
pub struct FlightRoute {
    pub name: String,
    pub warmup_s: f64,
    pub duration_s: f64,
    pub speed_kmh: f64,
    pub fov_deg: Option<f32>,
    pub pitch_deg: f32,
    pub look_ahead_m: f32,
    pub time_of_day: Option<(i32, i32)>,
    pub weather: Option<String>,
    pub auto_exit: bool,
    pub menu_auto_continue: bool,
    pub skip_cutscenes: bool,
    pub trace_positions: bool,
    native: Option<NativeMode>,
    pub player_flight: bool,
    /// Where play mode sets the player down.
    pub spawn: Option<Vec3>,
    pub min_travel_m: f32,
    pub disable_dof: bool,
    pub capture_interval_s: f64,
    pub capture_window_s: Option<(f64, f64)>,
    pub waypoints: Vec<Waypoint>,
    pub hovers: Vec<HoverSpot>,
}

impl FlightRoute {
    pub fn parse(text: &str) -> Result<Self, String> {
        let mut route = Self {
            name: "unnamed".to_string(),
            warmup_s: 8.0,
            duration_s: 30.0,
            speed_kmh: 100.0,
            fov_deg: Some(58.0),
            pitch_deg: -7.0,
            look_ahead_m: 20.0,
            time_of_day: None,
            weather: None,
            auto_exit: true,
            menu_auto_continue: true,
            skip_cutscenes: true,
            trace_positions: false,
            native: None,
            player_flight: false,
            spawn: None,
            min_travel_m: 5.0,
            disable_dof: false,
            capture_interval_s: 5.0,
            capture_window_s: None,
            waypoints: Vec::new(),
            hovers: Vec::new(),
        };

        let mut skip_selected = false;
        let mut camera_only = false;
        let mut movement_requested = false;
        for (idx, raw) in text.trim_start_matches('\u{FEFF}').lines().enumerate() {
            let line_no = idx + 1;
            let line = raw.split('#').next().unwrap_or_default().trim();
            if line.is_empty() {
                continue;
            }
            let parts: Vec<&str> = line.split_whitespace().collect();
            let parse_f32 = |s: &str| -> Result<f32, String> {
                s.parse::<f32>()
                    .ok()
                    .filter(|v| v.is_finite())
                    .ok_or_else(|| format!("line {line_no}: invalid float `{s}`"))
            };
            let parse_f64 = |s: &str| -> Result<f64, String> {
                s.parse::<f64>()
                    .ok()
                    .filter(|v| v.is_finite())
                    .ok_or_else(|| format!("line {line_no}: invalid number `{s}`"))
            };
            let parse_bool = |s: &str| -> Result<bool, String> {
                match s.to_ascii_lowercase().as_str() {
                    "1" | "true" | "yes" | "on" => Ok(true),
                    "0" | "false" | "no" | "off" => Ok(false),
                    _ => Err(format!("line {line_no}: invalid bool `{s}`")),
                }
            };

            camera_only |= matches!(
                parts[0],
                "wp" | "hover" | "speed_kmh" | "look_ahead_m" | "pitch_deg" | "fov"
            );
            match parts.as_slice() {
                ["mode", mode] if !route.player_flight && route.native.is_none() => match *mode {
                    "gameplay" => route.native = Some(NativeMode::Walk),
                    "orbit" => route.native = Some(NativeMode::Orbit),
                    "play" => route.native = Some(NativeMode::Play),
                    "player_flight" => route.player_flight = true,
                    _ => return Err(format!("line {line_no}: unknown mode {mode}")),
                },
                ["min_travel_m", v] => {
                    route.min_travel_m = parse_f32(v)?;
                    if route.min_travel_m <= 0.0 {
                        return Err(format!("line {line_no}: min_travel_m must be positive"));
                    }
                    movement_requested = true;
                }
                ["spawn", x, y, z] => {
                    route.spawn = Some(Vec3::new(parse_f32(x)?, parse_f32(y)?, parse_f32(z)?));
                }
                ["name", v] => route.name = (*v).to_string(),
                ["warmup_s", v] => {
                    let secs = parse_f64(v)?;
                    if secs < 0.0 {
                        return Err(format!("line {line_no}: warmup_s must be >= 0"));
                    }
                    route.warmup_s = secs;
                }
                ["duration_s", v] => {
                    let secs = parse_f64(v)?;
                    if secs <= 0.0 {
                        return Err(format!("line {line_no}: duration_s must be > 0"));
                    }
                    route.duration_s = secs;
                }
                ["speed_kmh", "auto"] => route.speed_kmh = 0.0,
                ["speed_kmh", v] => {
                    let kmh = parse_f64(v)?;
                    if kmh < 0.0 {
                        return Err(format!("line {line_no}: speed_kmh must be >= 0"));
                    }
                    route.speed_kmh = kmh;
                }
                ["fov", "keep" | "title" | "default"] => route.fov_deg = None,
                ["fov", v] => {
                    let fov = parse_f32(v)?;
                    if !(10.0..=125.0).contains(&fov) {
                        return Err(format!("line {line_no}: fov must be in 10..=125"));
                    }
                    route.fov_deg = Some(fov);
                }
                ["pitch_deg", v] => route.pitch_deg = parse_f32(v)?.clamp(-85.0, 85.0),
                ["look_ahead_m", v] => {
                    let la = parse_f32(v)?;
                    if la < 0.5 {
                        return Err(format!("line {line_no}: look_ahead_m must be >= 0.5"));
                    }
                    route.look_ahead_m = la;
                }
                ["time_of_day", "keep" | "default"] => route.time_of_day = None,
                ["time_of_day", v] => {
                    let (hh, mm) = v
                        .split_once(':')
                        .ok_or_else(|| format!("line {line_no}: time_of_day must be HH:MM"))?;
                    let h: i32 = hh
                        .parse()
                        .map_err(|_| format!("line {line_no}: invalid hour `{hh}`"))?;
                    let m: i32 = mm
                        .parse()
                        .map_err(|_| format!("line {line_no}: invalid minute `{mm}`"))?;
                    if !(0..=23).contains(&h) || !(0..=59).contains(&m) {
                        return Err(format!("line {line_no}: time_of_day out of range `{v}`"));
                    }
                    route.time_of_day = Some((h, m));
                }
                ["weather", "keep" | "default" | "none"] => route.weather = None,
                ["weather", v] => route.weather = Some((*v).to_ascii_lowercase()),
                ["auto_exit", v] => route.auto_exit = parse_bool(v)?,
                ["menu_auto_continue", v] => route.menu_auto_continue = parse_bool(v)?,
                ["skip_cutscenes", v] => {
                    route.skip_cutscenes = parse_bool(v)?;
                    skip_selected = true;
                }
                ["trace_positions", v] => route.trace_positions = parse_bool(v)?,
                ["disable_dof", v] => route.disable_dof = parse_bool(v)?,
                ["capture_window_s", a, b] => {
                    let bounds = (parse_f64(a)?, parse_f64(b)?);
                    if route.capture_window_s.replace(bounds).is_some() {
                        return Err(format!("line {line_no}: duplicate capture window"));
                    }
                }
                ["capture_interval_s", v] => {
                    let iv = parse_f64(v)?;
                    if iv < 0.0 {
                        return Err(format!("line {line_no}: capture_interval_s must be >= 0"));
                    }
                    route.capture_interval_s = iv;
                }
                ["wp", x, y, z] => route.waypoints.push(Waypoint {
                    pos: Vec3::new(parse_f32(x)?, parse_f32(y)?, parse_f32(z)?),
                    look_at: None,
                }),
                ["wp", x, y, z, lx, ly, lz] => route.waypoints.push(Waypoint {
                    pos: Vec3::new(parse_f32(x)?, parse_f32(y)?, parse_f32(z)?),
                    look_at: Some(Vec3::new(parse_f32(lx)?, parse_f32(ly)?, parse_f32(lz)?)),
                }),
                ["hover", label, x, y, z, yaw, pitch, dwell] => {
                    let dwell_s = parse_f64(dwell)?;
                    if dwell_s <= 0.0 {
                        return Err(format!("line {line_no}: hover dwell must be > 0"));
                    }
                    route.hovers.push(HoverSpot {
                        label: (*label).to_string(),
                        pos: Vec3::new(parse_f32(x)?, parse_f32(y)?, parse_f32(z)?),
                        yaw_deg: parse_f32(yaw)?,
                        pitch_deg: parse_f32(pitch)?.clamp(-85.0, 85.0),
                        dwell_s,
                    });
                }
                _ => return Err(format!("line {line_no}: unrecognized directive `{line}`")),
            }
        }

        if let Some((a, b)) = route.capture_window_s
            && (a < 0.0 || b <= a || b > route.duration_s || !route.hovers.is_empty())
        {
            return Err("capture_window_s needs 0 <= start < end <= duration_s on a timed route".to_owned());
        }
        if movement_requested && route.native != Some(NativeMode::Walk) {
            return Err("min_travel_m requires mode gameplay".to_owned());
        }
        let play = route.native == Some(NativeMode::Play);
        if play != route.spawn.is_some() {
            return Err("mode play and spawn belong together".to_owned());
        }
        if play {
            if camera_only || route.weather.is_some() || route.disable_dof || route.warmup_s < 1.0 {
                return Err("play uses the native camera, weather and depth of field, and needs at least 1 s warmup".to_owned());
            }
            if skip_selected && !route.skip_cutscenes {
                return Err("play sets the player down after the startup skip".to_owned());
            }
            route.fov_deg = None;
            route.auto_exit = false;
            return Ok(route);
        }
        if route.native.is_some() {
            if camera_only || route.time_of_day.is_some() || route.weather.is_some() || route.disable_dof {
                return Err("gameplay uses native camera, time, weather and depth of field".to_owned());
            }
            if !skip_selected {
                route.skip_cutscenes = false;
            }
            route.fov_deg = None;
            return Ok(route);
        }
        if route.player_flight
            && (!route.hovers.is_empty() || !route.skip_cutscenes || !route.auto_exit
                || route.warmup_s < 1.0)
        {
            return Err("player_flight requires a timed spline, startup skip, at least 1 s warmup and auto_exit".to_owned());
        }
        if route.hovers.is_empty() && route.waypoints.len() < 2 {
            return Err("route must contain either at least 2 `wp` entries or at least 1 `hover` entry".to_string());
        }
        Ok(route)
    }
}

/// Centripetal Catmull-Rom spline (`alpha = 0.5`) with arc-length lookup table
/// so speed along any 3D curved path is strictly constant in meters/second.
#[derive(Clone, Debug)]
pub struct ArcSpline {
    points: Vec<Vec3>,
    cum_dist: Vec<f64>,
    total_len: f64,
}

impl ArcSpline {
    pub fn build(waypoints: &[Waypoint]) -> Result<Self, String> {
        if waypoints.len() < 2 {
            return Err("spline needs at least 2 waypoints".to_string());
        }
        let n = waypoints.len();
        let mut pts = Vec::with_capacity(n + 2);
        // Reflect start and end points to create smooth natural endpoint tangents.
        let p_first = waypoints[0].pos.scale(2.0).sub(waypoints[1].pos);
        let p_last = waypoints[n - 1].pos.scale(2.0).sub(waypoints[n - 2].pos);
        pts.push(p_first);
        for wp in waypoints {
            pts.push(wp.pos);
        }
        pts.push(p_last);

        const SUBDIVS: usize = 128;
        let segs = n - 1;
        let mut samples = Vec::with_capacity(segs * SUBDIVS + 1);
        let mut cum = Vec::with_capacity(segs * SUBDIVS + 1);
        let mut total = 0.0f64;

        for seg in 0..segs {
            let p0 = pts[seg];
            let p1 = pts[seg + 1];
            let p2 = pts[seg + 2];
            let p3 = pts[seg + 3];
            let start_i = if seg == 0 { 0 } else { 1 };
            for i in start_i..=SUBDIVS {
                let u = i as f32 / SUBDIVS as f32;
                let p = catmull_rom_centripetal(p0, p1, p2, p3, u);
                if let Some(&prev) = samples.last() {
                    total += f64::from(p.dist(prev));
                }
                samples.push(p);
                cum.push(total);
            }
        }

        if total < 0.01 {
            return Err("spline total arc length must be > 0.01 m".to_string());
        }
        Ok(Self {
            points: samples,
            cum_dist: cum,
            total_len: total,
        })
    }

    pub fn total_len(&self) -> f64 {
        self.total_len
    }

    /// Samples exact position at arc-length distance `s` (meters from start).
    pub fn sample_pos(&self, s: f64) -> Vec3 {
        if s <= 0.0 {
            return self.points[0];
        }
        if s >= self.total_len {
            return *self.points.last().unwrap();
        }
        let idx = self.cum_dist.partition_point(|&d| d < s);
        if idx == 0 {
            return self.points[0];
        }
        let d0 = self.cum_dist[idx - 1];
        let d1 = self.cum_dist[idx];
        let span = (d1 - d0).max(1e-9);
        let t = ((s - d0) / span).clamp(0.0, 1.0) as f32;
        let a = self.points[idx - 1];
        let b = self.points[idx];
        a.add(b.sub(a).scale(t))
    }

    /// Computes smooth forward direction at distance `s` using `look_ahead_m`
    /// and tilts by `pitch_deg`. Near the route end, smoothly blends toward the
    /// final tangent so the camera never snaps.
    pub fn sample_forward(&self, s: f64, look_ahead_m: f32, pitch_deg: f32) -> Vec3 {
        let la = f64::from(look_ahead_m.max(1.0));
        let p_now = self.sample_pos(s);
        let dir = if s + la <= self.total_len {
            self.sample_pos(s + la).sub(p_now)
        } else {
            // Extrapolate smoothly using the final tangent over the remaining tail.
            let tail_start = (self.total_len - la).max(0.0);
            self.sample_pos(self.total_len).sub(self.sample_pos(tail_start))
        };
        apply_pitch_deg(dir, pitch_deg)
    }
}

fn catmull_rom_centripetal(p0: Vec3, p1: Vec3, p2: Vec3, p3: Vec3, u: f32) -> Vec3 {
    let dt = |a: Vec3, b: Vec3| -> f32 { a.dist(b).sqrt().max(1e-4) };
    let t0 = 0.0f32;
    let t1 = t0 + dt(p0, p1);
    let t2 = t1 + dt(p1, p2);
    let t3 = t2 + dt(p2, p3);
    let t = t1 + u * (t2 - t1);

    let lerp_t = |a: Vec3, b: Vec3, ta: f32, tb: f32| -> Vec3 {
        let denom = (tb - ta).max(1e-5);
        let w = (t - ta) / denom;
        a.scale(1.0 - w).add(b.scale(w))
    };

    let a1 = lerp_t(p0, p1, t0, t1);
    let a2 = lerp_t(p1, p2, t1, t2);
    let a3 = lerp_t(p2, p3, t2, t3);
    let b1 = lerp_t(a1, a2, t0, t2);
    let b2 = lerp_t(a2, a3, t1, t3);
    lerp_t(b1, b2, t1, t2)
}

enum Mode {
    Play {
        route: FlightRoute,
        run: play::Run,
    },
    Gameplay {
        route: FlightRoute,
        run: gameplay::Run,
    },
    ScoutOnly {
        last_log: Option<Instant>,
    },
    Flight {
        route: FlightRoute,
        spline: Option<ArcSpline>,
        phase: FlightPhase,
    },
}

enum FlightPhase {
    WaitingForWorld {
        stable_since: Option<Instant>,
    },
    Warmup {
        started: Instant,
        ticks: u32,
        last_log_s: u32,
        reload: Option<Instant>,
    },
    Flying {
        started: Instant,
        clock: FlightClock,
        ticks: u64,
        next_progress_s: f64,
        next_capture_s: f64,
        last_director: Option<&'static str>,
    },
    Hovering {
        spot_idx: usize,
        spot_started: Instant,
        spot_ticks: u32,
        captured: bool,
    },
    Finishing {
        started: Instant,
        final_pos: Vec3,
        final_fwd: Vec3,
        closed: bool,
    },
}

struct BenchEngine {
    mode: Mode,
    #[cfg(feature = "diagnostics")]
    recent: diagnostics::RecentFrames,
}

/// Keep the original integer names for existing routes. A sub-second
/// request must never overwrite another request rounded to the same second.
fn sample_name(scheduled: f64, interval: f64) -> String {
    if interval.fract() == 0.0 {
        format!("bench-t{scheduled:02.0}s")
    } else {
        format!("bench-t{scheduled}s")
    }
}

fn next_capture_time(t: f64, interval: f64) -> f64 {
    let candidate = (1.0 + (t / interval).floor()) * interval;
    // At some exact deadlines (4.3 / 0.1 for example) the quotient
    // rounds down. Do not request the same name on the following tick.
    if candidate > t { candidate } else { t + interval }
}

fn capture_tick(route: &FlightRoute, t: f64, tick: u64, next: &mut f64) {
    let periodic = route.capture_interval_s > 0.0 && t >= *next;
    let scheduled = *next;
    if periodic {
        // A slow frame can cross several deadlines. Do not label subsequent
        // frames with old times or ask for several captures of one present.
        *next = next_capture_time(t, route.capture_interval_s);
    }
    if route.capture_window_s.is_some_and(|(a, b)| (a..b).contains(&t)) {
        larp_gpu::capture::request_named(format!("bench-detail-{tick:06}-{:09}us", (t * 1e6).round() as u64));
    } else if periodic {
        larp_gpu::capture::request_named(sample_name(scheduled, route.capture_interval_s));
    }
}

fn finish_measurement(name: &str) {
    MEASURING.store(false, Ordering::Release);
    if let Some(m) = larp_gpu::capture::bench_finish() {
        tracing::info!(
            "[bench-flight] BENCHMARK_METRICS route={} frames={} total_s={:.3} avg_fps={:.2} avg_ms={:.3} p50_ms={:.2} p95_ms={:.2} p99_ms={:.2} p999_ms={:.2} worst_ms={:.2} best_ms={:.2} low1_fps={:.2} low01_fps={:.2} delta_p95_ms={:.2}",
            name, m.frames, m.total_s, m.avg_fps, m.avg_ms,
            m.p50_ms, m.p95_ms, m.p99_ms, m.p999_ms, m.worst_ms,
            m.best_ms, m.low1_fps, m.low01_fps, m.delta_p95_ms
        );
    }
}

fn image_size(base: usize) -> usize {
    // SAFETY: mapped PE headers contain `e_lfanew` at +0x3c and `SizeOfImage` at NT+0x50.
    unsafe {
        let nt = base + ((base + 0x3c) as *const u32).read_unaligned() as usize;
        ((nt + 0x50) as *const u32).read_unaligned() as usize
    }
}

fn read_bytes(base: usize, rva: usize, n: usize) -> Vec<u8> {
    if rva.saturating_add(n) > image_size(base) {
        return Vec::new();
    }
    // SAFETY: checked inside mapped image.
    unsafe { std::slice::from_raw_parts((base + rva) as *const u8, n) }.to_vec()
}

/// `SYS_PAUSE`'s bit for the title's pause requests of category 2, which
/// only its static-collision check makes (`0x1423D5150`): game time is held
/// until the static collision (`StaticBounds`) around the player is loaded.
const SYS_PAUSE_STREAMING: u8 = 2;

/// The title's flags that say whether its world runs, read at one moment.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
struct WorldFlags {
    ui_frontend: u8,
    user_pause: u8,
    menu_pause: u8,
    sys_pause: u8,
    local_player: u64,
    /// The camera's position is finite and away from the origin.
    placed: bool,
}

impl WorldFlags {
    unsafe fn read(base: usize, live_pos: Vec3) -> Self {
        // SAFETY: verified build 1.0.2.1 RVAs inside mapped `.data`.
        unsafe {
            WorldFlags {
                ui_frontend: *((base + UI_FRONTEND_ACTIVE) as *const u8),
                user_pause: *((base + USER_PAUSE) as *const u8),
                menu_pause: *((base + MENU_PAUSE) as *const u8),
                sys_pause: *((base + SYS_PAUSE) as *const u8),
                local_player: ((base + LOCAL_PLAYER) as *const u64).read_unaligned(),
                placed: live_pos.is_finite() && (live_pos.x.abs() > 1.0 || live_pos.y.abs() > 1.0),
            }
        }
    }

    fn is_live(&self) -> bool {
        self.ui_frontend == 0
            && self.user_pause == 0
            && self.menu_pause == 0
            && self.sys_pause == 0
            && self.local_player != 0
            && self.placed
    }

    /// The title holds game time only for its streaming
    /// ([`SYS_PAUSE_STREAMING`]): every other condition of [`Self::is_live`]
    /// holds.
    fn streaming_only(&self) -> bool {
        self.sys_pause == SYS_PAUSE_STREAMING
            && WorldFlags {
                sys_pause: 0,
                ..*self
            }
            .is_live()
    }

    /// Every condition of [`Self::is_live`] that fails, in words.
    fn why_not(&self) -> String {
        let mut why = Vec::new();
        if self.sys_pause & SYS_PAUSE_STREAMING != 0 {
            why.push(
                "the title holds game time until the static collision (StaticBounds) around the player is loaded \
                 (SYS_PAUSE category 2: streaming is behind)"
                    .to_owned(),
            );
        }
        if self.sys_pause & !SYS_PAUSE_STREAMING != 0 {
            why.push(format!(
                "a system pause (SYS_PAUSE {:#x})",
                self.sys_pause & !SYS_PAUSE_STREAMING
            ));
        }
        if self.ui_frontend != 0 {
            why.push("the frontend menu is open".to_owned());
        }
        if self.user_pause != 0 {
            why.push("the player paused".to_owned());
        }
        if self.menu_pause != 0 {
            why.push("the pause menu is open".to_owned());
        }
        if self.local_player == 0 {
            why.push("there is no local player".to_owned());
        }
        if !self.placed {
            why.push("the camera is not placed in the world".to_owned());
        }
        if why.is_empty() {
            "the world is live".to_owned()
        } else {
            why.join(", ")
        }
    }
}

/// Explain a rejected flight even when detailed diagnostics are disabled.
fn abort_cause(world: &WorldFlags, refused: bool, waited: Option<Duration>) -> String {
    const REFUSED: &str = "the player flight stopped following the camera (the player must stay at least 1 m \
                           behind it and within 12 m of it)";
    let mut cause = match (refused, world.is_live()) {
        (true, true) => format!("the world is live; {REFUSED}"),
        (true, false) => format!("{REFUSED}; the world: {}", world.why_not()),
        (false, true) => "the world resumed after the streaming deadline".to_owned(),
        (false, false) => world.why_not(),
    };
    if let Some(waited) = waited {
        cause.push_str(&format!(
            "; the flight had waited {} ms for a streaming pause (it waits out at most {} ms)",
            waited.as_millis(),
            STREAMING_HOLD_MAX.as_millis()
        ));
    }
    cause
}

/// The longest streaming pause of the title ([`SYS_PAUSE_STREAMING`]) a
/// player flight waits out. While the title holds game time until the
/// static collision around the player is loaded, the flight's clock stops
/// and its camera stays where it is; the frames of the pause still count in
/// the measurement. A longer pause, or any other reason the world stops,
/// still ends the flight. Pauses of 0.1 to 1.8 s were seen during flights.
const STREAMING_HOLD_MAX: Duration = Duration::from_secs(2);

/// The most flight time one frame advances a player flight. A longer frame
/// (the title stalled) would move the camera further than the player can
/// follow: it is placed 3 m behind the camera and may be at most 12 m from
/// it, so at 100 km/h a frame of about 320 ms ends the flight. The long
/// frame still counts in full in the measurement.
const FRAME_ADVANCE_MAX: Duration = Duration::from_millis(250);

/// A player flight's clock: the time since the flight began, less the
/// streaming pauses it waited out and what long frames did not advance it.
#[derive(Clone, Copy, Debug, Default, PartialEq)]
struct FlightClock {
    /// The frame the current pause was first seen at, and the flight time
    /// that stays until it ends.
    hold: Option<(Instant, Duration)>,
    /// The previous frame.
    last: Option<Instant>,
    /// Pauses waited out that ended: how many, how long in all and the
    /// longest.
    holds: u32,
    held: Duration,
    longest: Duration,
    /// Frames longer than [`FRAME_ADVANCE_MAX`]: how many, the time they
    /// did not advance the flight in all and the longest frame.
    shortened: u32,
    cut: Duration,
    longest_frame: Duration,
}

/// What a player flight does at one frame ([`FlightClock::step`]). Every
/// flight time is the time since the flight began, less the pauses waited
/// out and what long frames did not advance it.
#[derive(Clone, Copy, Debug, PartialEq)]
enum ClockStep {
    /// The world is live: fly on at this flight time. `waited` is the pause
    /// that ended at this frame; `long` is this frame's length if it was
    /// longer than [`FRAME_ADVANCE_MAX`].
    Fly {
        t: Duration,
        waited: Option<Duration>,
        long: Option<Duration>,
    },
    /// The title holds game time for its streaming: stay at this flight
    /// time. `long` as for [`ClockStep::Fly`].
    Hold { t: Duration, long: Option<Duration> },
    /// The world stopped for another reason, or the pause outlasted
    /// [`STREAMING_HOLD_MAX`]: end the flight at this flight time. `waited`
    /// is how long a pause had been waited for.
    Stop {
        t: Duration,
        waited: Option<Duration>,
    },
}

impl ClockStep {
    fn t(&self) -> Duration {
        match *self {
            ClockStep::Fly { t, .. } | ClockStep::Hold { t, .. } | ClockStep::Stop { t, .. } => t,
        }
    }

    fn finishes(&self, duration_s: f64) -> bool {
        matches!(self, Self::Fly { t, .. } if t.as_secs_f64() >= duration_s)
    }
}

impl FlightClock {
    fn flight_time(&self, started: Instant, now: Instant) -> Duration {
        now.saturating_duration_since(started)
            .saturating_sub(self.held)
            .saturating_sub(self.cut)
    }

    fn step(&mut self, started: Instant, now: Instant, world: &WorldFlags) -> ClockStep {
        let frame = now.saturating_duration_since(self.last.replace(now).unwrap_or(started));
        if let Some((since, t)) = self.hold {
            let waited = now.saturating_duration_since(since);
            // Check the deadline even if this is the first live tick after the pause.
            let live = world.is_live();
            if waited > STREAMING_HOLD_MAX || (!live && !world.streaming_only()) {
                return ClockStep::Stop {
                    t,
                    waited: Some(waited),
                };
            }
            if live {
                // Fly on from where the pause began, without a jump.
                self.hold = None;
                self.holds += 1;
                self.held += waited;
                self.longest = self.longest.max(waited);
                return ClockStep::Fly {
                    t: self.flight_time(started, now),
                    waited: Some(waited),
                    long: None,
                };
            }
            return ClockStep::Hold { t, long: None };
        }
        let long = (frame > FRAME_ADVANCE_MAX).then(|| {
            self.shortened += 1;
            self.cut += frame - FRAME_ADVANCE_MAX;
            self.longest_frame = self.longest_frame.max(frame);
            frame
        });
        let t = self.flight_time(started, now);
        if world.is_live() {
            return ClockStep::Fly {
                t,
                waited: None,
                long,
            };
        }
        if !world.streaming_only() {
            return ClockStep::Stop { t, waited: None };
        }
        self.hold = Some((now, t));
        ClockStep::Hold { t, long }
    }
}

unsafe fn read_clock(base: usize) -> (i32, i32, i32) {
    // SAFETY: verified `CClock` (`0x0AB5_CDD0..DC`) inside mapped `.data`.
    unsafe {
        let ptr = (base + CLOCK_HMSMS) as *const i32;
        (ptr.read_unaligned(), ptr.add(1).read_unaligned(), ptr.add(2).read_unaligned())
    }
}

unsafe fn pin_clock(base: usize, hour: i32, minute: i32) {
    // SAFETY: verified `CClock` (`0x0AB5_CDD0..DC`) inside mapped `.data`.
    unsafe {
        let ptr = (base + CLOCK_HMSMS) as *mut i32;
        ptr.write_unaligned(hour);
        ptr.add(1).write_unaligned(minute);
        ptr.add(2).write_unaligned(0);
        ptr.add(3).write_unaligned(0);
    }
}

/// RAGE lowercase Jenkins one-at-a-time (`Joaat32`) hash used by `CWeather`.
pub fn joaat32_lower(s: &str) -> u32 {
    let mut hash: u32 = 0;
    for b in s.bytes() {
        hash = hash.wrapping_add(u32::from(b.to_ascii_lowercase()));
        hash = hash.wrapping_add(hash.wrapping_shl(10));
        hash ^= hash.wrapping_shr(6);
    }
    hash = hash.wrapping_add(hash.wrapping_shl(3));
    hash ^= hash.wrapping_shr(11);
    hash = hash.wrapping_add(hash.wrapping_shl(15));
    hash
}

fn is_dry_weather_name(name: &str) -> bool {
    let lower = name.to_ascii_lowercase();
    !lower.contains("rain") && !lower.contains("thunder") && !lower.contains("storm") && !lower.contains("wet")
}

/// Applies deterministic clock and weather locks on the Main/Update thread
/// inside `on_scr_thread_update_all_after`, strictly serialized with
/// `CClock::Update` and `CWeather::Update`.
unsafe fn apply_clock_and_weather_locks(base: usize) {
    let start = CLOCK_START_HM.load(Ordering::Acquire);
    if start != u32::MAX && HAS_CLOCK_SET_TIME.load(Ordering::Acquire) {
        CLOCK_START_HM.store(u32::MAX, Ordering::Release);
        let (h, m) = ((start >> 8 & 0xFF) as i32, (start & 0xFF) as i32);
        // SAFETY: Main/Update thread, prologue verified at install.
        unsafe {
            type SetTimeFn = unsafe extern "C" fn(i32, i32, i32);
            let set_time: SetTimeFn = std::mem::transmute(base + CLOCK_SET_TIME_IMPL);
            set_time(h, m, 0);
            *((base + CLOCK_TIME_CHANGED_THIS_FRAME) as *mut u8) = 1;
        }
        tracing::info!("[bench-flight] clock set once to {h:02}:{m:02}, running on");
    }
    let hm = CLOCK_LOCK_HM.load(Ordering::Acquire);
    if hm != u32::MAX && HAS_CLOCK_SET_TIME.load(Ordering::Acquire) {
        let h = ((hm >> 8) & 0xFF) as i32;
        let m = (hm & 0xFF) as i32;
        // SAFETY: Main/Update thread; prologue verified at install.
        unsafe {
            if read_clock(base) != (h, m, 0) {
                type SetTimeFn = unsafe extern "C" fn(i32, i32, i32);
                let set_time: SetTimeFn = std::mem::transmute(base + CLOCK_SET_TIME_IMPL);
                set_time(h, m, 0);
                *((base + CLOCK_TIME_CHANGED_THIS_FRAME) as *mut u8) = 1;
            }
            *((base + CLOCK_SCRIPT_PAUSED) as *mut u8) = 1;
        }
        if !CLOCK_LOCK_LOGGED.swap(true, Ordering::Relaxed) {
            tracing::info!(
                "[bench-flight] locked clock via CClock::SetTime ({:02}:{:02}:00, ms_bScriptPaused=1)",
                h,
                m
            );
        }
    }

    let hash = WEATHER_LOCK_HASH.load(Ordering::Acquire);
    if hash != 0 && HAS_WEATHER_NATIVES.load(Ordering::Acquire) {
        // SAFETY: Main/Update thread; prologues verified at install.
        unsafe {
            let num_types = ((base + WEATHER_NUM_TYPES) as *const u32).read_unaligned();
            if num_types == 0 {
                return;
            }
            type FindTypeIndexFn = unsafe extern "C" fn(u32) -> u32;
            let find_idx: FindTypeIndexFn = std::mem::transmute(base + WEATHER_FIND_TYPE_INDEX_IMPL);
            let idx = find_idx(hash);
            if idx >= num_types {
                if !WEATHER_INVALID_LOGGED.swap(true, Ordering::Relaxed) {
                    tracing::warn!(
                        weather = WEATHER_LOCK_NAME.get().map_or("", String::as_str),
                        hash = format_args!("{hash:#010x}"),
                        num_types,
                        "[bench-flight] requested weather hash not found in CWeather::m_types"
                    );
                }
                return;
            }
            let dry = WEATHER_LOCK_DRY.load(Ordering::Relaxed);
            let prev = ((base + WEATHER_PREV_TYPE_IDX) as *const u32).read_unaligned();
            let next = ((base + WEATHER_NEXT_TYPE_IDX) as *const u32).read_unaligned();
            let forced = ((base + WEATHER_FORCED_TYPE_IDX) as *const i32).read_unaligned();
            if prev != idx || next != idx || forced != idx as i32 {
                type SetWeatherTypeFn = unsafe extern "C" fn(u32, u8, u8, u8, f32, u8, u8);
                let set_weather: SetWeatherTypeFn = std::mem::transmute(base + SET_WEATHER_TYPE_IMPL);
                set_weather(hash, 1, 1, 0, 0.0, 0, u8::from(dry));
            }
            *((base + WEATHER_FROZEN) as *mut u8) = 1;
            if dry {
                ((base + WEATHER_WETNESS_OVERRIDE) as *mut f32).write_unaligned(0.0);
                ((base + WEATHER_PUDDLE_OVERRIDE) as *mut f32).write_unaligned(0.0);
                ((base + WEATHER_PUDDLE_CLAMPED) as *mut f32).write_unaligned(0.0);
            }
            if !WEATHER_LOCK_LOGGED.swap(true, Ordering::Relaxed) {
                tracing::info!(
                    "[bench-flight] locked weather via MISC::SET_WEATHER_TYPE (weather={} hash={:#010x} idx={} frozen=true dry={})",
                    WEATHER_LOCK_NAME.get().map_or("", String::as_str),
                    hash,
                    idx,
                    dry
                );
            }
        }
    }
}

/// The mode of the title's depth of field, once its manager is there.
///
/// # Safety
/// `base` is the title image of build [`FRAME_BUILD`].
pub(crate) unsafe fn depth_of_field_mode(base: usize) -> Option<*mut i32> {
    // SAFETY: the caller's image.
    let manager = unsafe { ((base + DOF_MGR_PTR) as *const usize).read_unaligned() };
    ptr_ok(manager).then_some((manager + DOF_MGR_MODE_OFF) as *mut i32)
}

/// # Safety
/// `base` is the title image of build [`FRAME_BUILD`] and `frame` the camera frame it commits.
pub(crate) unsafe fn disable_depth_of_field(base: usize, frame: *mut u8) {
    // SAFETY: the shared hook is gated on the full image hash and the entry prologue.
    let manager = unsafe { ((base + DOF_MGR_PTR) as *const usize).read_unaligned() };
    unsafe { neutralize_dof(manager, frame) };
}

unsafe fn neutralize_dof(mgr: usize, frame: *mut u8) {
    // 1. Neutralize `camFrame` DoF fields to `camFrame::camFrame()` defaults (`FUN_140809010`).
    //    Clearing `+0x78` (`0.0`) also turns off `FUN_141fb3ee0`'s secondary DoF flag (`DAT_1491890c0`).
    unsafe {
        frame.add(0x60).cast::<f32>().write_unaligned(1.5);
        frame.add(0x64).cast::<f32>().write_unaligned(0.0);
        frame.add(0x68).cast::<f32>().write_unaligned(100_000_000.0);
        frame.add(0x6C).cast::<f32>().write_unaligned(0.0);
        frame.add(0x70).cast::<f32>().write_unaligned(1.0);
        frame.add(0x74).cast::<f32>().write_unaligned(0.0);
        frame.add(0x78).cast::<f32>().write_unaligned(0.0);
        frame.add(0x7C).cast::<[f32; 9]>().write_unaligned([0.0; 9]);
        let flags_ptr = frame.add(0xA4).cast::<u16>();
        let flags = flags_ptr.read_unaligned() & !FLAG_SHALLOW_DOF;
        flags_ptr.write_unaligned(flags);

        // 2. Disable `CDepthOfField` runtime mode (`*(i32*)(DAT_149e24e70 + 0x1B8) = 0`) so
        //    GPU depth-buffer autofocus (`FUN_140983960` / `FUN_1428eaea0` / `FUN_1445129c0`)
        //    stays off and `FUN_141fb3c60` binds the clean unblurred scene texture.
        if ptr_ok(mgr) {
            let mode_ptr = (mgr + DOF_MGR_MODE_OFF) as *mut i32;
            let prev = mode_ptr.read_unaligned();
            if prev != 0 {
                mode_ptr.write_unaligned(0);
                if !DOF_DISABLED_LOGGED.swap(true, Ordering::Relaxed) {
                    tracing::info!(
                        "camera: disabled Depth-of-Field / Autofocus (mode {}->0)",
                        prev
                    );
                }
            }
        }
    }
}

unsafe fn write_cam_frame(
    frame: *mut u8,
    pos: Vec3,
    forward_hint: Vec3,
    fov_deg: Option<f32>,
    cut: bool,
) {
    let (r, f, u) = build_basis(forward_hint);
    let packed = pack_world_pos(pos);
    // SAFETY: `frame` is the live 176-byte `camFrame` passed in `rcx` to `FUN_140f51cb0`.
    unsafe {
        frame.cast::<[f32; 4]>().write_unaligned([r.x, r.y, r.z, 0.0]);
        frame.add(0x10).cast::<[f32; 4]>().write_unaligned([f.x, f.y, f.z, 0.0]);
        frame.add(0x20).cast::<[f32; 4]>().write_unaligned([u.x, u.y, u.z, 0.0]);
        frame.add(0x30).cast::<[f32; 4]>().write_unaligned(packed);
        if let Some(fov) = fov_deg {
            frame.add(0x50).cast::<f32>().write_unaligned(fov.clamp(1.0, 130.0));
        }
        let flags_ptr = frame.add(0xA4).cast::<u16>();
        let mut flags = flags_ptr.read_unaligned();
        flags |= FLAG_USE_CAMERA_AS_FOCUS;
        if cut {
            flags |= FLAG_CUT_MASK;
        } else {
            flags &= !FLAG_CUT_MASK;
        }
        flags_ptr.write_unaligned(flags);
    }
}

fn ptr_ok(at: usize) -> bool {
    at >= 0x1_0000 && (at >> 47) == 0 && (at & 3) == 0
}

fn clean_process_exit() -> ! {
    exit_with_status(0)
}

fn exit_with_status(code: i32) -> ! {
    // Persist newly drawn pipeline keys (`drawn-pipelines.txt`) and any pending
    // shader/blob records before exiting so repeat runs don't re-hit warm-blob
    // stalls from the final 20 s of the flight (F1).
    larp_gpu::pipeline::save_pipeline_cache();
    larp_gpu::shutdown_nvidia();
    let _ = std::io::stdout().flush();
    let _ = std::io::stderr().flush();
    std::thread::sleep(Duration::from_millis(120));
    larp_gpu::finish_debug_messages();
    std::process::exit(code);
}

/// Pre-entry hook on `CIISPage_Update` (`0x1427ED280`): auto-confirms the
/// "Select Account" IIS page immediately once ready, without needing input pulses.
unsafe extern "C" fn on_iis_page_update(regs: *mut Regs) {
    let _ = std::panic::catch_unwind(|| {
        if !MENU_AUTO_CONTINUE.load(Ordering::Acquire) || WORLD_VISIBLE.load(Ordering::Acquire) {
            return;
        }
        let cd = IIS_COOLDOWN.load(Ordering::Relaxed);
        if cd > 0 {
            IIS_COOLDOWN.store(cd - 1, Ordering::Relaxed);
            return;
        }
        let page = unsafe { (*regs).rcx as usize };
        if !ptr_ok(page) {
            return;
        }
        let base = page as *mut u8;
        // SAFETY: `CIISPage` fields verified via Ghidra (`CIISPage_Update` `0x1427ED280`).
        unsafe {
            let flow_event = base.add(IIS_FLOW_EVENT_OFF).cast::<u32>().read_unaligned();
            let can_continue = *base.add(IIS_CAN_CONTINUE_OFF);
            let prompt_visible = *base.add(IIS_PROMPT_VISIBLE_OFF);
            let user_xuid = base.add(IIS_USER_XUID_OFF).cast::<u64>().read_unaligned();
            let picker_open = *base.add(IIS_PICKER_OPEN_OFF);
            let init_pending = *base.add(IIS_INIT_PENDING_OFF);
            let init_ready = *base.add(IIS_INIT_READY_OFF);
            if can_continue == 1
                && prompt_visible == 1
                && user_xuid != 0
                && picker_open == 0
                && init_pending == 0
                && init_ready == 0
                && flow_event == 0
            {
                base.add(IIS_FLOW_EVENT_OFF)
                    .cast::<u32>()
                    .write_unaligned(IIS_FLOW_EVENT_CONFIRM_ACCOUNT);
                IIS_COOLDOWN.store(120, Ordering::Relaxed);
                let n = IIS_CONFIRMS.fetch_add(1, Ordering::Relaxed) + 1;
                if n <= 4 {
                    tracing::info!(
                        "[bench-flight] IIS auto-confirmed (xuid={:#018x}, count={})",
                        user_xuid, n
                    );
                }
            }
        }
    });
}

/// Pre-entry hook on `ioGameInputDeviceManager_AssignUnassignedDevice`
/// (`0x1406AEB00`), where `ioGameInputDeviceManager_Update` already holds the
/// manager's critical section. Moves every valid device in the unassigned pool
/// (`mgr + 0x560`) into local staging Slot 0 (`mgr + 0x28`) so hands-off IIS
/// confirmation never triggers the console "Controller disconnected" modal.
unsafe extern "C" fn on_assign_unassigned_device(regs: *mut Regs) {
    #[repr(C, align(32))]
    struct AlignedEntry([u8; GI_ENTRY_SIZE]);

    let _ = std::panic::catch_unwind(|| {
        if !MENU_AUTO_CONTINUE.load(Ordering::Acquire) {
            return;
        }
        let base = BASE.load(Ordering::Acquire);
        let mgr_addr = unsafe { (*regs).rcx as usize };
        if base == 0 || !ptr_ok(mgr_addr) {
            return;
        }
        let mgr = mgr_addr as *mut u8;
        // SAFETY: all 5 GameInput helpers verified by prologue in `install()`,
        // and caller holds the GameInput device manager critical section.
        unsafe {
            type IsValidFn = unsafe extern "C" fn(*const u8) -> u8;
            type CopyFn = unsafe extern "C" fn(*mut u8, *const u8) -> *mut u8;
            type RemoveFn = unsafe extern "C" fn(*mut u8, *const u8);
            type AddDeviceFn = unsafe extern "C" fn(*mut u8, *const u8);
            type ComReleaseFn = unsafe extern "C" fn(*mut u8) -> u32;

            let is_valid: IsValidFn = std::mem::transmute(base + GI_ENTRY_IS_VALID);
            let copy_entry: CopyFn = std::mem::transmute(base + GI_ENTRY_COPY);
            let remove_dev: RemoveFn = std::mem::transmute(base + GI_REMOVE_DEVICE);
            let add_dev: AddDeviceFn = std::mem::transmute(base + GI_SLOT_ADD_DEVICE);

            let slot0 = mgr.add(GI_MGR_SLOT0_OFF);
            let mut idx = 0u32;
            for _ in 0..GI_MAX_UNASSIGNED_SCAN {
                let count = mgr.add(GI_MGR_UNASSIGNED_COUNT_OFF).cast::<u32>().read_unaligned();
                if count == 0 || count > GI_MAX_UNASSIGNED_SCAN || idx >= count {
                    break;
                }
                let data_ptr = mgr.add(GI_MGR_UNASSIGNED_DATA_OFF).cast::<usize>().read_unaligned();
                if !ptr_ok(data_ptr) {
                    break;
                }
                let src = (data_ptr as *const u8).add((idx as usize) * GI_ENTRY_SIZE);
                if is_valid(src) == 0 {
                    idx += 1;
                    continue;
                }
                let mut local = AlignedEntry([0u8; GI_ENTRY_SIZE]);
                copy_entry(local.0.as_mut_ptr(), src);
                remove_dev(mgr, local.0.as_ptr());
                add_dev(slot0, local.0.as_ptr());
                let com_addr = local
                    .0
                    .as_ptr()
                    .add(GI_ENTRY_COM_PTR_OFF)
                    .cast::<usize>()
                    .read_unaligned();
                if ptr_ok(com_addr) {
                    let vtable = (com_addr as *const usize).read_unaligned();
                    if ptr_ok(vtable) {
                        let rel_addr = (vtable as *const usize).add(COM_RELEASE_VTABLE_SLOT).read_unaligned();
                        if ptr_ok(rel_addr) {
                            let release: ComReleaseFn = std::mem::transmute(rel_addr);
                            release(com_addr as *mut u8);
                        }
                    }
                }
                let total = GI_DEVICES_ASSIGNED.fetch_add(1, Ordering::Relaxed) + 1;
                let slot0_count = mgr.add(GI_MGR_SLOT0_COUNT_OFF).cast::<u32>().read_unaligned();
                let remaining = mgr.add(GI_MGR_UNASSIGNED_COUNT_OFF).cast::<u32>().read_unaligned();
                if total <= 8 {
                    tracing::info!(
                        "[bench-flight] bound unassigned GameInput device to slot 0 (slot0={}, remaining={}, #{})",
                        slot0_count, remaining, total
                    );
                }
                if remaining >= count {
                    idx += 1;
                }
            }
        }
    });
}

/// Pre-entry hook on `Story000_StartContentMode` (`0x142AFE990`): once the world
/// is visible, temporarily masks `modeHash == 0x1DE05EB0` during the startup window.
unsafe extern "C" fn on_story000_start_content_mode(regs: *mut Regs) {
    let _ = std::panic::catch_unwind(|| {
        if !SKIP_CUTSCENES.load(Ordering::Acquire)
            || !WORLD_VISIBLE.load(Ordering::Acquire)
            || WORLD_CLEAN.load(Ordering::Acquire)
        {
            return;
        }
        // SAFETY: saved volatile registers from callhook thunk.
        let r = unsafe { &mut *regs };
        if (r.rcx as u32) == STORY000_MODE_HASH {
            r.rcx = 0;
            let n = STORY_MODES_BLOCKED.fetch_add(1, Ordering::Relaxed) + 1;
            if n <= 8 {
                tracing::info!("[bench-flight] blocked Story000_StartContentMode (#{})", n);
            }
        }
    });
}

/// Pre-entry hook on `scrThread_UpdateAll` (`0x143DEC110`): redirects return to
/// `on_scr_thread_update_all_after` so script teardown executes on the game
/// thread with exact script TLS context right after the native scheduler tick.
unsafe extern "C" fn on_scr_thread_update_all_before(regs: *mut Regs) {
    let after = SCR_THREAD_AFTER.load(Ordering::Relaxed);
    if after == 0 {
        return;
    }
    // SAFETY: saved register block from callhook thunk.
    let r = unsafe { &mut *regs };
    SCR_THREAD_CALLS.with(|stack| stack.borrow_mut().push(r.ret));
    r.ret = after as u64;
}

/// Limit the teardown to identified boot scripts. Never finish arbitrary
/// animation scenes. State 6/7 also occurs throughout normal world streaming.
fn boot_thread(name: u32, tid: u32, state: u8, clean: bool) -> bool {
    !clean && tid != 0 && state < 5 && matches!(name, STORY000_THREAD | INTRO_THREAD)
}

unsafe fn stop_boot_threads(base: usize) -> u32 {
    let mut killed = 0u32;
    // SAFETY: verified build 1.0.2.1 globals `g_ActiveScrThreadsArray` / `g_ActiveScrThreadsCount`.
    unsafe {
        let initial_count = ((base + ACTIVE_SCR_THREADS_COUNT) as *const u16).read_unaligned();
        if initial_count == 0 || initial_count > SCR_THREAD_MAX_COUNT {
            return 0;
        }
        type GtaThreadKillFn = unsafe extern "C" fn(*mut u8);
        for i in 0..initial_count {
            let cur_count = ((base + ACTIVE_SCR_THREADS_COUNT) as *const u16).read_unaligned();
            if i >= cur_count || cur_count > SCR_THREAD_MAX_COUNT {
                break;
            }
            let elements = ((base + ACTIVE_SCR_THREADS_ARRAY) as *const usize).read_unaligned();
            if !ptr_ok(elements) {
                break;
            }
            let thread_addr = (elements as *const usize).add(usize::from(i)).read_unaligned();
            if !ptr_ok(thread_addr) {
                continue;
            }
            let thread = thread_addr as *mut u8;
            let tid = thread.add(SCR_THREAD_ID_OFF).cast::<u32>().read_unaligned();
            let state = *thread.add(SCR_THREAD_STATE_OFF);
            let name_hash = thread.add(SCR_THREAD_NAME_HASH_OFF).cast::<u32>().read_unaligned();
            if !boot_thread(name_hash, tid, state, WORLD_CLEAN.load(Ordering::Acquire)) {
                continue;
            }
            let vtable = (thread as *const usize).read_unaligned();
            if !ptr_ok(vtable) {
                continue;
            }
            let kill_addr = (vtable as *const usize).add(SCR_THREAD_VTABLE_KILL_SLOT).read_unaligned();
            if !ptr_ok(kill_addr) {
                continue;
            }
            let kill_fn: GtaThreadKillFn = std::mem::transmute(kill_addr);
            kill_fn(thread);
            killed += 1;
            let total = STORY_THREADS_KILLED.fetch_add(1, Ordering::Relaxed) + 1;
            if total <= 12 {
                tracing::info!(
                    "[bench-flight] stopped boot GtaThread tid={} hash={:#010x} state={}->5 (total={})",
                    tid, name_hash, state, total
                );
            }
        }
    }
    killed
}

unsafe fn disable_script_cams(base: usize) {
    if !HAS_RENDER_SCRIPT_CAMS.load(Ordering::Relaxed) {
        return;
    }
    // SAFETY: prologue-verified `CAM::RENDER_SCRIPT_CAMS` impl `0x145B7EB50`.
    unsafe {
        type RenderScriptCamsFn = unsafe extern "C" fn(u8, u8, u32, u32, u8, u32);
        let f: RenderScriptCamsFn = std::mem::transmute(base + RENDER_SCRIPT_CAMS_IMPL);
        f(0, 0, 0, 1, 0, 0);
    }
}

unsafe extern "C" fn on_scr_thread_update_all_after(_rax: u64, ret_slot: *mut u64) {
    let real_ret = SCR_THREAD_CALLS.with(|stack| stack.borrow_mut().pop().unwrap_or(0));
    // SAFETY: `ret_slot` is the stack slot prepared by `callhook::after_stub`.
    unsafe {
        *ret_slot = real_ret;
    }
    let _ = std::panic::catch_unwind(|| {
        let already_in = IN_SCR_AFTER.with(|f| {
            let mut b = f.borrow_mut();
            if *b {
                true
            } else {
                *b = true;
                false
            }
        });
        if already_in {
            return;
        }
        struct Reset;
        impl Drop for Reset {
            fn drop(&mut self) {
                IN_SCR_AFTER.with(|f| *f.borrow_mut() = false);
            }
        }
        let _reset = Reset;

        let base = BASE.load(Ordering::Acquire);
        let skip_cutscenes = SKIP_CUTSCENES.load(Ordering::Acquire);
        let env_lock_wanted = CLOCK_LOCK_HM.load(Ordering::Acquire) != u32::MAX
            || CLOCK_START_HM.load(Ordering::Acquire) != u32::MAX
            || WEATHER_LOCK_HASH.load(Ordering::Acquire) != 0;
        if base == 0 || (!skip_cutscenes && !env_lock_wanted) {
            return;
        }
        if WORLD_CLEAN.load(Ordering::Acquire) {
            player_flight::script_tick();
        }
        // Wait until local player exists AND the boot loading screen has faded in!
        // Never kill Story000 threads while faded out, or the loading screen stalls.
        let local_player = unsafe { ((base + LOCAL_PLAYER) as *const u64).read_unaligned() };
        if local_player == 0 {
            return;
        }
        if !WORLD_VISIBLE.load(Ordering::Acquire) {
            let faded_out = if HAS_FADE_CHECK.load(Ordering::Relaxed) {
                // SAFETY: prologue-verified `CAM::IS_SCREEN_FADED_OUT` impl `0x14208DB70`.
                unsafe {
                    type IsFadedOutFn = unsafe extern "C" fn() -> u8;
                    let f: IsFadedOutFn = std::mem::transmute(base + IS_SCREEN_FADED_OUT_IMPL);
                    f() != 0
                }
            } else {
                false
            };
            if faded_out {
                return;
            }
            WORLD_VISIBLE.store(true, Ordering::Release);
            tracing::info!(
                "[bench-flight] WORLD_VISIBLE (loading screen cleared; checking benchmark startup policy)"
            );
        }

        if skip_cutscenes && !WORLD_CLEAN.load(Ordering::Acquire) {
            let killed = unsafe { stop_boot_threads(base) };
            if killed > 0 {
                unsafe { disable_script_cams(base) };
                POST_KILL_CLEANUP_TICKS.store(4, Ordering::Relaxed);
                CLEAN_TICKS.store(0, Ordering::Relaxed);
            } else {
                let rem = POST_KILL_CLEANUP_TICKS.load(Ordering::Relaxed);
                if rem > 0 {
                    let next = rem - 1;
                    POST_KILL_CLEANUP_TICKS.store(next, Ordering::Relaxed);
                    if next == 0 {
                        unsafe { disable_script_cams(base) };
                    }
                } else {
                    let ticks = CLEAN_TICKS.fetch_add(1, Ordering::Relaxed) + 1;
                    if ticks >= 25 {
                        WORLD_CLEAN.store(true, Ordering::Release);
                        tracing::info!(
                            "[bench-flight] WORLD_CLEAN (startup window closed, killed_threads={}, scene_policy=untouched)",
                            STORY_THREADS_KILLED.load(Ordering::Relaxed)
                        );
                    }
                }
            }
        }

        if env_lock_wanted && (!skip_cutscenes || WORLD_CLEAN.load(Ordering::Acquire)) {
            unsafe { apply_clock_and_weather_locks(base) };
        }
    });
}

/// Whether depth of field is off for the whole run (`LARP_DISABLE_DOF`, the launcher's option):
/// the settings menu's own switch then does nothing.
pub fn depth_of_field_is_off() -> bool {
    FORCE_DOF_OFF.load(Ordering::Relaxed)
}

fn reject_player_flight(now: Instant, pos: Vec3, fwd: Vec3) -> FlightPhase {
    player_flight::stop(true);
    tracing::error!("[bench-flight] player flight rejected, requesting restoration");
    if MEASURING.swap(false, Ordering::AcqRel) {
        let _ = larp_gpu::capture::bench_finish();
    }
    FlightPhase::Finishing {
        started: now,
        final_pos: pos,
        final_fwd: fwd,
        closed: false,
    }
}

/// Entry callback on `FUN_140f51cb0(camFrame *rcx)` (`camManager::CommitRenderedFrame`).
unsafe extern "C" fn on_commit_frame(regs: *mut Regs) {
    let _ = std::panic::catch_unwind(|| {
        let base = BASE.load(Ordering::Acquire);
        if base == 0 {
            return;
        }
        // SAFETY: `regs` is the hook thunk's saved register block; `rcx` is `camFrame*`.
        let frame_ptr = unsafe { (*regs).rcx as *mut u8 };
        if frame_ptr.is_null() || (frame_ptr as usize) < 0x1_0000 {
            return;
        }
        // The global option also applies in normal play, scout mode and warmup.
        // Do not touch the benchmark engine or sample world state in normal play.
        let force_dof_off = FORCE_DOF_OFF.load(Ordering::Relaxed);
        if force_dof_off {
            unsafe { disable_depth_of_field(base, frame_ptr) };
        } else {
            // SAFETY: as above.
            unsafe { crate::picture::camera_frame(base, frame_ptr) };
        }
        let Some(engine_lock) = ENGINE.get() else {
            return;
        };
        let (live_pos, live_fwd, live_fov) = unsafe {
            let fwd_raw = frame_ptr.add(0x10).cast::<[f32; 4]>().read_unaligned();
            let pos_raw = frame_ptr.add(0x30).cast::<[f32; 4]>().read_unaligned();
            let fov = frame_ptr.add(0x50).cast::<f32>().read_unaligned();
            (
                unpack_world_pos(pos_raw),
                Vec3::new(fwd_raw[0], fwd_raw[1], fwd_raw[2]),
                fov,
            )
        };
        let world = unsafe { WorldFlags::read(base, live_pos) };
        let is_live = world.is_live();
        let now = Instant::now();
        let mut guard = engine_lock.lock().unwrap_or_else(|e| e.into_inner());
        let engine = &mut *guard;
        #[cfg(feature = "diagnostics")]
        engine.recent.seen(now);
        match &mut engine.mode {
            Mode::Play { route, run } => {
                let ready = is_live && WORLD_CLEAN.load(Ordering::Acquire);
                if ready {
                    WAITING_FOR_WORLD.store(false, Ordering::Relaxed);
                }
                run.tick(route, now, base, ready, (live_pos, live_fwd, live_fov));
            }
            Mode::Gameplay { route, run } => {
                let ready = is_live && (!route.skip_cutscenes || WORLD_CLEAN.load(Ordering::Acquire));
                if ready {
                    WAITING_FOR_WORLD.store(false, Ordering::Relaxed);
                }
                run.tick(route, now, base, ready, live_pos, live_fwd);
            }
            Mode::ScoutOnly { last_log } => {
                WAITING_FOR_WORLD.store(!is_live, Ordering::Relaxed);
                let should_log = last_log.is_none_or(|t| now.duration_since(t) >= Duration::from_secs(1));
                if is_live && should_log {
                    *last_log = Some(now);
                    let (h, m, s) = unsafe { read_clock(base) };
                    let yaw_deg = (-live_fwd.x).atan2(live_fwd.y).to_degrees();
                    let pitch_deg = live_fwd.z.clamp(-1.0, 1.0).asin().to_degrees();
                    tracing::info!(
                        "[bench-scout] pos=({:.2}, {:.2}, {:.2}) fwd=({:.3}, {:.3}, {:.3}) yaw={:.1} pitch={:.1} fov={:.1} clock={:02}:{:02}:{:02}",
                        live_pos.x, live_pos.y, live_pos.z,
                        live_fwd.x, live_fwd.y, live_fwd.z,
                        yaw_deg, pitch_deg, live_fov, h, m, s
                    );
                }
            }
            Mode::Flight { route, spline, phase } => {
                // Fallback direct memory pin only if `CClock::SetTime` native hook is unavailable.
                if let Some((h, m)) = route.time_of_day {
                    if !matches!(phase, FlightPhase::WaitingForWorld { .. })
                        && (!HAS_CLOCK_SET_TIME.load(Ordering::Relaxed) || !SCR_HOOK_ACTIVE.load(Ordering::Relaxed))
                    {
                        unsafe { pin_clock(base, h, m) };
                    }
                }
                if !force_dof_off && route.disable_dof && !matches!(phase, FlightPhase::WaitingForWorld { .. }) {
                    unsafe { disable_depth_of_field(base, frame_ptr) };
                }

                match phase {
                    FlightPhase::WaitingForWorld { stable_since } => {
                        WAITING_FOR_WORLD.store(true, Ordering::Relaxed);
                        let cutscene_ready = !route.skip_cutscenes
                            || !SCR_HOOK_ACTIVE.load(Ordering::Acquire)
                            || WORLD_CLEAN.load(Ordering::Acquire);
                        if is_live && cutscene_ready {
                            let since = *stable_since.get_or_insert(now);
                            if now.duration_since(since).as_secs_f64() >= WORLD_SETTLE_SECS {
                                WAITING_FOR_WORLD.store(false, Ordering::Relaxed);
                                let (h, m, s) = unsafe { read_clock(base) };
                                tracing::info!(
                                    "[bench-flight] READY route={} live_cam=({:.2}, {:.2}, {:.2}) clock={:02}:{:02}:{:02}",
                                    route.name, live_pos.x, live_pos.y, live_pos.z, h, m, s
                                );
                                if !route.hovers.is_empty() {
                                    let first = &route.hovers[0];
                                    tracing::info!(
                                        "[bench-flight] HOVER_START spot={} pos=({:.2}, {:.2}, {:.2}) yaw={:.1} pitch={:.1} dwell_s={:.1}",
                                        first.label, first.pos.x, first.pos.y, first.pos.z,
                                        first.yaw_deg, first.pitch_deg, first.dwell_s
                                    );
                                    let fwd = dir_from_yaw_pitch_deg(first.yaw_deg, first.pitch_deg);
                                    unsafe { write_cam_frame(frame_ptr, first.pos, fwd, route.fov_deg, true) };
                                    *phase = FlightPhase::Hovering {
                                        spot_idx: 0,
                                        spot_started: now,
                                        spot_ticks: 1,
                                        captured: false,
                                    };
                                } else if let Some(sp) = spline.as_ref() {
                                    let p0 = sp.sample_pos(0.0);
                                    let f0 = sp.sample_forward(0.0, route.look_ahead_m, route.pitch_deg);
                                    tracing::info!(
                                        "[bench-flight] WARMUP_START route={} warmup_s={:.1} pos=({:.2}, {:.2}, {:.2}) spline_len_m={:.1}",
                                        route.name, route.warmup_s, p0.x, p0.y, p0.z, sp.total_len()
                                    );
                                    if route.player_flight
                                        && (!SCR_HOOK_ACTIVE.load(Ordering::Acquire)
                                            || !player_flight::aim(p0, f0, false))
                                    {
                                        *phase = reject_player_flight(now, p0, f0);
                                        return;
                                    }
                                    unsafe { write_cam_frame(frame_ptr, p0, f0, route.fov_deg, true) };
                                    *phase = FlightPhase::Warmup {
                                        started: now,
                                        ticks: 1,
                                        last_log_s: 0,
                                        reload: None,
                                    };
                                }
                            }
                        } else {
                            *stable_since = None;
                        }
                    }

                    FlightPhase::Warmup { started, ticks, last_log_s, reload } => {
                        let Some(sp) = spline.as_ref() else { return };
                        let p0 = sp.sample_pos(0.0);
                        let f0 = sp.sample_forward(0.0, route.look_ahead_m, route.pitch_deg);
                        let cut = *ticks < CUT_TICKS;
                        *ticks = ticks.saturating_add(1);
                        unsafe { write_cam_frame(frame_ptr, p0, f0, route.fov_deg, cut) };

                        let elapsed = now.duration_since(*started).as_secs_f64();
                        let sec = elapsed as u32;
                        if sec > *last_log_s && sec % 2 == 0 {
                            *last_log_s = sec;
                            tracing::debug!(
                                "[bench-flight] WARMUP t={:.1}/{:.1}s",
                                elapsed, route.warmup_s
                            );
                        }
                        if route.player_flight {
                            // A cross-map move can put the world back into loading.
                            // Require a full warmup after the last such transition.
                            if !player_flight::aim(p0, f0, is_live && elapsed >= route.warmup_s) {
                                *phase = reject_player_flight(now, p0, f0);
                                return;
                            }
                            if !is_live {
                                if reload.is_none() {
                                    tracing::info!(
                                        "[bench-flight] waiting for world after placement native={live_pos:?}"
                                    );
                                }
                                let since = *reload.get_or_insert(now);
                                if now.duration_since(since).as_secs_f64() >= 30.0 {
                                    *phase = reject_player_flight(now, p0, f0);
                                    return;
                                }
                                *started = now;
                                return;
                            }
                            if reload.take().is_some() {
                                tracing::info!("[bench-flight] world ready after placement native={live_pos:?}");
                                *last_log_s = 0;
                            }
                        }
                        if elapsed >= route.warmup_s {
                            let speed_kmh = if route.speed_kmh > 0.0 {
                                route.speed_kmh
                            } else {
                                (sp.total_len() / route.duration_s) * 3.6
                            };
                            let (h, m, s) = unsafe { read_clock(base) };
                            tracing::info!(
                                "[bench-flight] BENCHMARK_START route={}{} duration_s={:.2} speed_kmh={:.2} spline_len_m={:.2} pos=({:.2}, {:.2}, {:.2}) clock={:02}:{:02}:{:02}",
                                route.name, if route.player_flight { " mode=player_flight" } else { "" },
                                route.duration_s, speed_kmh, sp.total_len(),
                                p0.x, p0.y, p0.z, h, m, s
                            );
                            begin_measurement(now, route.player_flight);
                            if route.capture_interval_s > 0.0 {
                                larp_gpu::capture::request_named("bench-t00s");
                            }
                            *phase = FlightPhase::Flying {
                                started: now,
                                clock: FlightClock::default(),
                                ticks: 0,
                                next_progress_s: 5.0,
                                last_director: None,
                                next_capture_s: if route.capture_interval_s > 0.0 {
                                    route.capture_interval_s
                                } else {
                                    f64::INFINITY
                                },
                            };
                        }
                    }

                    FlightPhase::Flying {
                        started,
                        clock,
                        ticks,
                        next_progress_s,
                        next_capture_s,
                        last_director,
                    } => {
                        let Some(sp) = spline.as_ref() else { return };
                        // Only a player flight stops for the world, waits out
                        // a streaming pause or shortens a long frame; a camera
                        // flight flies on.
                        let step = if route.player_flight {
                            clock.step(*started, now, &world)
                        } else {
                            ClockStep::Fly {
                                t: now.duration_since(*started),
                                waited: None,
                                long: None,
                            }
                        };
                        let elapsed = step.t().as_secs_f64();
                        let t = elapsed.min(route.duration_s);
                        let speed_mps = if route.speed_kmh > 0.0 {
                            route.speed_kmh / 3.6
                        } else {
                            sp.total_len() / route.duration_s
                        };
                        let dist_m = (speed_mps * t).min(sp.total_len());
                        let pos = sp.sample_pos(dist_m);
                        let fwd = sp.sample_forward(dist_m, route.look_ahead_m, route.pitch_deg);
                        *ticks = ticks.saturating_add(1);
                        if route.player_flight {
                            // Every tick, held ones too, measures the player once.
                            let stopped = matches!(step, ClockStep::Stop { .. });
                            if stopped || !player_flight::aim(pos, fwd, true) {
                                let waited = match step {
                                    ClockStep::Stop { waited, .. } => waited,
                                    _ => None,
                                };
                                tracing::error!(
                                    "[bench-flight] lost player flight at t={elapsed:.3} live={is_live} native={live_pos:?}"
                                );
                                let cause = abort_cause(&world, !stopped, waited);
                                #[cfg(feature = "diagnostics")]
                                let cause = diagnostics::with_details(
                                    cause,
                                    engine.recent.longest(),
                                    crate::modules::dstorage::backlog(),
                                );
                                tracing::info!("[bench-flight] abort cause: {cause}");
                                *phase = reject_player_flight(now, pos, fwd);
                                return;
                            }
                            if let ClockStep::Fly {
                                waited: Some(waited),
                                ..
                            } = step
                            {
                                tracing::info!(
                                    "[bench-flight] waited out a streaming pause at t={elapsed:.3}: {} ms (pause {} of the flight)",
                                    waited.as_millis(),
                                    clock.holds
                                );
                            }
                            if let ClockStep::Fly {
                                long: Some(frame), ..
                            }
                            | ClockStep::Hold {
                                long: Some(frame), ..
                            } = step
                            {
                                tracing::info!(
                                    "[bench-flight] long frame at t={elapsed:.3}: {} ms, the flight advanced {} ms (long frame {} of the flight)",
                                    frame.as_millis(),
                                    FRAME_ADVANCE_MAX.as_millis(),
                                    clock.shortened
                                );
                            }
                        }
                        unsafe { write_cam_frame(frame_ptr, pos, fwd, route.fov_deg, false) };
                        if let Some(input) = MEASUREMENT.get() {
                            input.publish(if elapsed > route.duration_s {
                                Duration::from_secs_f64(route.duration_s)
                            } else {
                                step.t()
                            });
                        }

                        if elapsed < route.duration_s {
                            capture_tick(route, elapsed, *ticks, next_capture_s);
                        }

                        // A pause can begin on the very tick that reaches the endpoint.
                        let finished = step.finishes(route.duration_s);
                        let progress = elapsed >= *next_progress_s && elapsed < route.duration_s;
                        if route.trace_positions {
                            let director = observation::director(base);
                            if last_director.replace(director) != Some(director)
                                || progress
                                || finished
                            {
                                observation::log(base, elapsed, live_pos, pos, director);
                            }
                        }
                        if progress {
                            tracing::info!(
                                "[bench-flight] PROGRESS t={:.2}s dist_m={:.1} speed_kmh={:.1} ticks={} pos=({:.2}, {:.2}, {:.2})",
                                elapsed, dist_m, speed_mps * 3.6, *ticks, pos.x, pos.y, pos.z
                            );
                            *next_progress_s += 5.0;
                        }

                        if finished {
                            finish_measurement(&route.name);
                            if route.capture_interval_s > 0.0 {
                                larp_gpu::capture::request_named("bench-end");
                            }
                            tracing::info!(
                                "[bench-flight] BENCHMARK_END route={}{} elapsed_s={:.3} dist_m={:.2} speed_kmh={:.2} ticks={} pos=({:.2}, {:.2}, {:.2})",
                                route.name, if route.player_flight { " mode=player_flight" } else { "" },
                                elapsed, dist_m, speed_mps * 3.6, *ticks, pos.x, pos.y, pos.z
                            );
                            if route.player_flight {
                                tracing::info!(
                                    "[bench-flight] streaming pauses waited out: {} for {} ms in all, longest {} ms; \
                                     long frames shortened: {} by {} ms in all, longest frame {} ms; flight took {:.3} s",
                                    clock.holds,
                                    clock.held.as_millis(),
                                    clock.longest.as_millis(),
                                    clock.shortened,
                                    clock.cut.as_millis(),
                                    clock.longest_frame.as_millis(),
                                    now.duration_since(*started).as_secs_f64()
                                );
                                player_flight::stop(false);
                            }
                            *phase = FlightPhase::Finishing {
                                started: now,
                                final_pos: pos,
                                final_fwd: fwd,
                                closed: false,
                            };
                        }
                    }

                    FlightPhase::Hovering {
                        spot_idx,
                        spot_started,
                        spot_ticks,
                        captured,
                    } => {
                        let spot = &route.hovers[*spot_idx];
                        let fwd = dir_from_yaw_pitch_deg(spot.yaw_deg, spot.pitch_deg);
                        let cut = *spot_ticks < CUT_TICKS;
                        *spot_ticks = spot_ticks.saturating_add(1);
                        unsafe { write_cam_frame(frame_ptr, spot.pos, fwd, route.fov_deg, cut) };

                        let elapsed = now.duration_since(*spot_started).as_secs_f64();
                        if !*captured && elapsed >= (spot.dwell_s - 0.6).max(0.5) {
                            *captured = true;
                            larp_gpu::capture::request_named(format!("scout-{}", spot.label));
                            tracing::info!(
                                "[bench-flight] HOVER_CAPTURE spot={} pos=({:.2}, {:.2}, {:.2})",
                                spot.label, spot.pos.x, spot.pos.y, spot.pos.z
                            );
                        }
                        if elapsed >= spot.dwell_s {
                            let next = *spot_idx + 1;
                            if next < route.hovers.len() {
                                let ns = &route.hovers[next];
                                tracing::info!(
                                    "[bench-flight] HOVER_START spot={} pos=({:.2}, {:.2}, {:.2}) yaw={:.1} pitch={:.1} dwell_s={:.1}",
                                    ns.label, ns.pos.x, ns.pos.y, ns.pos.z,
                                    ns.yaw_deg, ns.pitch_deg, ns.dwell_s
                                );
                                *spot_idx = next;
                                *spot_started = now;
                                // The same view goes on without a cut: one every 3 s flickered in a
                                // still picture, which free play at the same place did not.
                                *spot_ticks = if ns.same_view(spot) { CUT_TICKS } else { 0 };
                                *captured = false;
                            } else {
                                tracing::info!(
                                    "[bench-flight] BENCHMARK_END route={} hovers={}",
                                    route.name, route.hovers.len()
                                );
                                *phase = FlightPhase::Finishing {
                                    started: now,
                                    final_pos: spot.pos,
                                    final_fwd: fwd,
                                    closed: false,
                                };
                            }
                        }
                    }

                    FlightPhase::Finishing {
                        started,
                        final_pos,
                        final_fwd,
                        closed,
                    } => {
                        unsafe { write_cam_frame(frame_ptr, *final_pos, *final_fwd, route.fov_deg, false) };
                        if route.auto_exit && !*closed && now.duration_since(*started).as_secs_f64() >= FINISH_FLUSH_SECS {
                            *closed = true;
                            if route.player_flight && !player_flight::restored() {
                                tracing::error!("[bench-flight] player flight failed or restoration unconfirmed");
                                exit_with_status(2);
                            }
                            tracing::info!("[bench-flight] AUTO_EXIT flushing logs and exiting cleanly (code 0)");
                            clean_process_exit();
                        }
                    }
                }
            }
        }
    });
}

/// Whether scripted menu auto-continue is enabled for this run.
pub(crate) fn menu_auto_continue() -> bool {
    MENU_AUTO_CONTINUE.load(Ordering::Acquire)
}

/// Whether the benchmark is still waiting for the live 3D world to load.
pub(crate) fn waiting_for_world() -> bool {
    WAITING_FOR_WORLD.load(Ordering::Relaxed)
}

pub(crate) const FRAME_BUILD: &str = "b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93";

fn disable_dof_requested(value: &str) -> bool {
    matches!(value.trim().to_ascii_lowercase().as_str(), "1" | "on" | "true")
}

// Legend[FAC] (FiXaFAiL): VIrage needs the same camera entry as both installers.
fn virage_loaded(loaded: impl Fn(&str) -> bool) -> bool {
    loaded("VIrage.asi") || loaded("virage.dll")
}

pub(crate) fn virage_owns_camera() -> bool {
    use windows_sys::Win32::System::LibraryLoader::GetModuleHandleW;

    // Recheck at each installer. A file on disk or a failed load must not disable the camera.
    let present = virage_loaded(|name| {
        let wide: Vec<u16> = name.encode_utf16().chain([0]).collect();
        // SAFETY: NUL-terminated name. Only test for presence, never keep or release the handle.
        unsafe { !GetModuleHandleW(wide.as_ptr()).is_null() }
    });
    if present {
        static NOTICE: std::sync::Once = std::sync::Once::new();
        NOTICE.call_once(|| {
            tracing::info!(
                "camera: VIrage owns CommitRenderedFrame, Legend DOF control, flight and scout unavailable"
            );
        });
    }
    present
}

/// One consumer-independent entry point for the rendered frame of build 1.0.2.1.
/// With no benchmark or depth-of-field override, the picture controls decide whether to use it.
///
/// # Safety
/// `base` is the mapped title image and no title thread runs yet.
pub unsafe fn install(blake3_hex: &str, base: usize) {
    let verified = blake3_hex.eq_ignore_ascii_case(FRAME_BUILD);
    let flight_path = std::env::var_os("LARP_BENCH_FLIGHT").filter(|v| !v.is_empty());
    let scout_on = larp_core::switch::on("LARP_BENCH_SCOUT");
    let bench = flight_path.is_some() || scout_on;
    let disable_dof = std::env::var("LARP_DISABLE_DOF").is_ok_and(|v| disable_dof_requested(&v));
    if !bench && !disable_dof {
        return;
    }
    if !verified {
        tracing::warn!("camera: unsupported image for CommitRenderedFrame, hook skipped");
        return;
    }
    if virage_owns_camera() {
        return;
    }

    let found = read_bytes(base, COMMIT_RENDERED_FRAME, COMMIT_PROLOGUE.len());
    if found != COMMIT_PROLOGUE {
        tracing::warn!(
            ?found,
            "camera: CommitRenderedFrame prologue mismatch at title+{:#x} — hook skipped",
            COMMIT_RENDERED_FRAME
        );
        return;
    }

    if !bench {
        BASE.store(base, Ordering::Release);
        unsafe { install_frame_hook(base, disable_dof) };
        return;
    }

    let mode = if let Some(path_os) = flight_path {
        let path = PathBuf::from(&path_os);
        let text = match std::fs::read_to_string(&path) {
            Ok(t) => t,
            Err(e) => {
                tracing::error!(path = %path.display(), error = %e, "bench-flight: cannot read route file");
                return;
            }
        };
        let route = match FlightRoute::parse(&text) {
            Ok(r) => r,
            Err(e) => {
                tracing::error!(path = %path.display(), error = %e, "bench-flight: invalid route file");
                return;
            }
        };
        if (route.player_flight || route.spawn.is_some()) && !player_flight::configure(base) {
            tracing::error!("bench-flight: unsupported player flight build or native entry");
            return;
        }
        let spline = if route.native.is_none() && route.hovers.is_empty() {
            match ArcSpline::build(&route.waypoints) {
                Ok(sp) => {
                    if route.speed_kmh > 0.0 {
                        let needed = (route.speed_kmh / 3.6) * route.duration_s;
                        if sp.total_len() + 1.0 < needed {
                            tracing::warn!(
                                spline_len_m = sp.total_len(),
                                needed_m = needed,
                                "bench-flight: route shorter than speed*duration; camera will hold at endpoint"
                            );
                        }
                    }
                    Some(sp)
                }
                Err(e) => {
                    tracing::error!(path = %path.display(), error = %e, "bench-flight: invalid spline");
                    return;
                }
            }
        } else {
            None
        };
        MENU_AUTO_CONTINUE.store(route.menu_auto_continue, Ordering::Release);
        SKIP_CUTSCENES.store(route.skip_cutscenes, Ordering::Release);
        WAITING_FOR_WORLD.store(true, Ordering::Release);
        if let Some(spawn) = route.spawn {
            if let Some((h, m)) = route.time_of_day {
                CLOCK_START_HM.store(((h as u32) << 8) | (m as u32), Ordering::Release);
            }
            tracing::info!(path = %path.display(), route = %route.name, ?spawn, "bench-flight: play start");
            Mode::Play { route, run: play::Run::default() }
        } else if route.native.is_some() {
            tracing::info!(
                path = %path.display(),
                route = %route.name,
                skip_cutscenes = route.skip_cutscenes,
                "bench-flight: gameplay control with native camera and environment"
            );
            Mode::Gameplay { route, run: gameplay::Run::default() }
        } else {
            let eff_time = std::env::var("LARP_BENCH_TIME")
                .ok()
                .and_then(|v| {
                    let (hh, mm) = v.trim().split_once(':')?;
                    let h: i32 = hh.parse().ok()?;
                    let m: i32 = mm.parse().ok()?;
                    ((0..=23).contains(&h) && (0..=59).contains(&m)).then_some((h, m))
                })
                .or(route.time_of_day);
            if let Some((h, m)) = eff_time {
                CLOCK_LOCK_HM.store(((h as u32) << 8) | (m as u32), Ordering::Release);
            }
            let eff_weather = std::env::var("LARP_BENCH_WEATHER")
                .ok()
                .map(|s| s.trim().to_ascii_lowercase())
                .filter(|s| !s.is_empty() && !matches!(s.as_str(), "keep" | "default" | "none"))
                .or_else(|| route.weather.clone());
            if let Some(w) = eff_weather {
                let hash = joaat32_lower(&w);
                WEATHER_LOCK_DRY.store(is_dry_weather_name(&w), Ordering::Release);
                let _ = WEATHER_LOCK_NAME.set(w);
                WEATHER_LOCK_HASH.store(hash, Ordering::Release);
            }
            tracing::info!(
                path = %path.display(),
                route = %route.name,
                waypoints = route.waypoints.len(),
                hovers = route.hovers.len(),
                warmup_s = route.warmup_s,
                duration_s = route.duration_s,
                speed_kmh = route.speed_kmh,
                skip_cutscenes = route.skip_cutscenes,
                weather = WEATHER_LOCK_NAME.get().map_or("keep", String::as_str),
                "bench-flight: route loaded"
            );
            Mode::Flight {
                route,
                spline,
                phase: FlightPhase::WaitingForWorld { stable_since: None },
            }
        }
    } else {
        MENU_AUTO_CONTINUE.store(true, Ordering::Release);
        SKIP_CUTSCENES.store(false, Ordering::Release);
        WAITING_FOR_WORLD.store(true, Ordering::Release);
        tracing::info!("bench-scout: passive coordinate logger enabled (LARP_BENCH_SCOUT=1)");
        Mode::ScoutOnly { last_log: None }
    };

    let _ = ENGINE.set(Mutex::new(BenchEngine {
        mode,
        #[cfg(feature = "diagnostics")]
        recent: diagnostics::RecentFrames::default(),
    }));
    BASE.store(base, Ordering::Release);

    // Install optional build-1.0.2.1 IIS auto-confirm & cutscene-teardown hooks
    // (each prologue-checked).
    if MENU_AUTO_CONTINUE.load(Ordering::Acquire) {
        let gi_helpers_ok = read_bytes(base, GI_ASSIGN_UNASSIGNED, GI_ASSIGN_PROLOGUE.len()) == GI_ASSIGN_PROLOGUE
            && read_bytes(base, GI_ENTRY_IS_VALID, GI_ENTRY_IS_VALID_PROLOGUE.len()) == GI_ENTRY_IS_VALID_PROLOGUE
            && read_bytes(base, GI_ENTRY_COPY, GI_ENTRY_COPY_PROLOGUE.len()) == GI_ENTRY_COPY_PROLOGUE
            && read_bytes(base, GI_REMOVE_DEVICE, GI_REMOVE_PROLOGUE.len()) == GI_REMOVE_PROLOGUE
            && read_bytes(base, GI_SLOT_ADD_DEVICE, GI_SLOT_ADD_PROLOGUE.len()) == GI_SLOT_ADD_PROLOGUE;
        if gi_helpers_ok {
            if let Err(e) = unsafe {
                callhook::hook_entry(
                    base + GI_ASSIGN_UNASSIGNED,
                    &GI_ASSIGN_PROLOGUE,
                    on_assign_unassigned_device,
                )
            } {
                tracing::warn!(error = %e, "bench-flight: GameInput auto-assign hook failed");
            } else {
                tracing::info!(
                    at = format_args!("{:#x}", PREFERRED + GI_ASSIGN_UNASSIGNED),
                    "bench-flight: GameInput Slot-0 auto-assign hook installed"
                );
            }
        }
        if read_bytes(base, IIS_PAGE_UPDATE, IIS_PAGE_PROLOGUE.len()) == IIS_PAGE_PROLOGUE {
            if let Err(e) = unsafe { callhook::hook_entry(base + IIS_PAGE_UPDATE, &IIS_PAGE_PROLOGUE, on_iis_page_update) } {
                tracing::warn!(error = %e, "bench-flight: CIISPage_Update hook failed");
            } else {
                tracing::info!(
                    at = format_args!("{:#x}", PREFERRED + IIS_PAGE_UPDATE),
                    "bench-flight: CIISPage_Update auto-confirm hook installed"
                );
            }
        }
    }
    let need_scr_hook = SKIP_CUTSCENES.load(Ordering::Acquire)
        || CLOCK_LOCK_HM.load(Ordering::Acquire) != u32::MAX
        || WEATHER_LOCK_HASH.load(Ordering::Acquire) != 0;
    if need_scr_hook {
        HAS_FADE_CHECK.store(
            read_bytes(base, IS_SCREEN_FADED_OUT_IMPL, IS_SCREEN_FADED_OUT_BYTES.len()) == IS_SCREEN_FADED_OUT_BYTES,
            Ordering::Release,
        );
        HAS_RENDER_SCRIPT_CAMS.store(
            read_bytes(base, RENDER_SCRIPT_CAMS_IMPL, RENDER_SCRIPT_CAMS_BYTES.len()) == RENDER_SCRIPT_CAMS_BYTES,
            Ordering::Release,
        );
        HAS_CLOCK_SET_TIME.store(
            read_bytes(base, CLOCK_SET_TIME_IMPL, CLOCK_SET_TIME_PROLOGUE.len()) == CLOCK_SET_TIME_PROLOGUE,
            Ordering::Release,
        );
        HAS_WEATHER_NATIVES.store(
            read_bytes(base, WEATHER_FIND_TYPE_INDEX_IMPL, WEATHER_FIND_TYPE_INDEX_PROLOGUE.len())
                == WEATHER_FIND_TYPE_INDEX_PROLOGUE
                && read_bytes(base, SET_WEATHER_TYPE_IMPL, SET_WEATHER_TYPE_PROLOGUE.len())
                    == SET_WEATHER_TYPE_PROLOGUE,
            Ordering::Release,
        );
        if read_bytes(base, SCR_THREAD_UPDATE_ALL, SCR_THREAD_UPDATE_ALL_PROLOGUE.len()) == SCR_THREAD_UPDATE_ALL_PROLOGUE {
            if let Ok(stub) = callhook::after_stub(on_scr_thread_update_all_after) {
                SCR_THREAD_AFTER.store(stub, Ordering::Release);
                if let Err(e) = unsafe {
                    callhook::hook_entry(
                        base + SCR_THREAD_UPDATE_ALL,
                        &SCR_THREAD_UPDATE_ALL_PROLOGUE,
                        on_scr_thread_update_all_before,
                    )
                } {
                    tracing::warn!(error = %e, "bench-flight: scrThread_UpdateAll hook failed");
                } else {
                    SCR_HOOK_ACTIVE.store(true, Ordering::Release);
                    tracing::info!(
                        at = format_args!("{:#x}", PREFERRED + SCR_THREAD_UPDATE_ALL),
                        fade_check = HAS_FADE_CHECK.load(Ordering::Relaxed),
                        render_script_cams = HAS_RENDER_SCRIPT_CAMS.load(Ordering::Relaxed),
                        clock_native = HAS_CLOCK_SET_TIME.load(Ordering::Relaxed),
                        weather_native = HAS_WEATHER_NATIVES.load(Ordering::Relaxed),
                        "bench-flight: scrThread_UpdateAll cutscene & environment lock hook installed"
                    );
                }
            }
        }
        if SKIP_CUTSCENES.load(Ordering::Acquire) {
            if read_bytes(base, STORY000_START_CONTENT_MODE, STORY000_PROLOGUE.len()) == STORY000_PROLOGUE {
                if let Err(e) = unsafe {
                    callhook::hook_entry(
                        base + STORY000_START_CONTENT_MODE,
                        &STORY000_PROLOGUE,
                        on_story000_start_content_mode,
                    )
                } {
                    tracing::warn!(error = %e, "bench-flight: Story000_StartContentMode hook failed");
                }
            }
        }
    }

    // SAFETY: prologue verified above and no title threads run yet.
    unsafe { install_frame_hook(base, disable_dof) };
}

/// Whether the hook of [`install`] is in place.
static FRAME_HOOKED: AtomicBool = AtomicBool::new(false);

pub(crate) fn frame_hooked() -> bool {
    FRAME_HOOKED.load(Ordering::Relaxed)
}

/// Has `before` called with the camera frame (`rcx`) at each commit of it.
///
/// # Safety
/// `base` is the mapped title image, no title thread runs yet and [`frame_hooked`] is false.
pub(crate) unsafe fn hook_camera_frame(base: usize, before: callhook::Before) -> Result<(), String> {
    // SAFETY: the caller's promise; the prologue is compared first.
    unsafe { callhook::hook_entry(base + COMMIT_RENDERED_FRAME, &COMMIT_PROLOGUE, before) }.map_err(|e| e.to_string())
}

/// Whether depth of field is off for the run: asked for (`LARP_DISABLE_DOF`) and the frame hook
/// that turns it off in place. Without the hook nothing turns it off, and the settings menu's
/// own switch must not be said to do nothing ([`depth_of_field_is_off`]).
fn dof_off(requested: bool, hooked: bool) -> bool {
    requested && hooked
}

/// Installs [`on_commit_frame`]; `disable_dof` is `LARP_DISABLE_DOF` as asked for, which holds
/// only once the hook is in place ([`dof_off`]).
///
/// # Safety
/// As [`hook_camera_frame`]'s: no title thread runs yet, so the flag is set before any reader.
unsafe fn install_frame_hook(base: usize, disable_dof: bool) {
    FORCE_DOF_OFF.store(disable_dof, Ordering::Relaxed);
    // SAFETY: the caller's promise.
    let hooked = unsafe { hook_camera_frame(base, on_commit_frame) };
    FORCE_DOF_OFF.store(dof_off(disable_dof, hooked.is_ok()), Ordering::Relaxed);
    match hooked {
        Ok(()) => {
            FRAME_HOOKED.store(true, Ordering::Relaxed);
            tracing::info!(
                at = format_args!("{:#x}", PREFERRED + COMMIT_RENDERED_FRAME),
                disable_dof = FORCE_DOF_OFF.load(Ordering::Relaxed),
                benchmark = ENGINE.get().is_some(),
                "camera: CommitRenderedFrame hook installed"
            );
        }
        Err(e) => {
            BASE.store(0, Ordering::Release);
            WAITING_FOR_WORLD.store(false, Ordering::Release);
            tracing::error!(error = %e, "camera: failed to install CommitRenderedFrame hook");
            if disable_dof {
                tracing::warn!(
                    "camera: LARP_DISABLE_DOF is not in effect (no frame hook); the settings menu's depth of field \
                     switch works as usual"
                );
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_a_loaded_virage_module_reserves_the_camera() {
        let only = |module: &str| virage_loaded(|name| module.eq_ignore_ascii_case(name));
        assert!(only("VIrage.asi"));
        assert!(only("VIRAGE.DLL"));
        assert!(!only("not-virage.dll"));
        assert!(!virage_loaded(|_| false));
    }

    fn live_world() -> WorldFlags {
        WorldFlags {
            local_player: 0x1234,
            placed: true,
            ..WorldFlags::default()
        }
    }

    #[test]
    fn a_world_that_is_not_live_names_every_failed_condition() {
        assert!(live_world().is_live());
        assert_eq!(live_world().why_not(), "the world is live");
        let streaming = WorldFlags {
            sys_pause: SYS_PAUSE_STREAMING,
            ..live_world()
        };
        assert!(!streaming.is_live());
        let why = streaming.why_not();
        assert!(
            why.contains("StaticBounds") && why.contains("SYS_PAUSE category 2"),
            "{why}"
        );
        assert!(!why.contains("system pause"), "{why}");
        let both = WorldFlags {
            sys_pause: 3,
            menu_pause: 1,
            ..live_world()
        };
        let why = both.why_not();
        assert!(
            why.contains("StaticBounds") && why.contains("a system pause (SYS_PAUSE 0x1)"),
            "{why}"
        );
        assert!(why.contains("the pause menu is open"), "{why}");
        let gone = WorldFlags {
            local_player: 0,
            placed: false,
            ..WorldFlags::default()
        };
        assert_eq!(
            gone.why_not(),
            "there is no local player, the camera is not placed in the world"
        );
    }

    #[cfg(feature = "diagnostics")]
    #[test]
    fn the_abort_cause_names_the_condition_the_longest_frame_and_the_backlog() {
        let streaming = WorldFlags {
            sys_pause: SYS_PAUSE_STREAMING,
            ..live_world()
        };
        let backlog = crate::modules::dstorage::Backlog {
            waiting: 412,
            running: 4,
            unsubmitted: 0,
            oldest_status: Some(Duration::from_millis(352)),
            last_submit: Some(Duration::from_millis(9)),
            workers: 4,
        };
        let cause = diagnostics::with_details(
            abort_cause(&streaming, false, Some(Duration::from_millis(2_064))),
            Some(Duration::from_millis(97)),
            Some(backlog),
        );
        assert!(
            cause.starts_with("the title holds game time until the static collision"),
            "{cause}"
        );
        assert!(
            cause.ends_with(
                "; the flight had waited 2064 ms for a streaming pause (it waits out at most 2000 ms)\
                 ; longest frame of the last 2 s 97 ms; DirectStorage 412 reads waiting, 4 running on 4 workers, \
                 0 enqueued and not submitted, oldest unwritten status entry submitted 352 ms ago, last Submit 9 ms ago"
            ),
            "{cause}"
        );
        let follow = diagnostics::with_details(
            abort_cause(&live_world(), true, None),
            Some(Duration::from_millis(331)),
            None,
        );
        assert!(
            follow.starts_with("the world is live; the player flight stopped following the camera"),
            "{follow}"
        );
        assert!(
            follow.ends_with("; longest frame of the last 2 s 331 ms; DirectStorage not started"),
            "{follow}"
        );
        // A refusal while a streaming pause is waited out names both.
        let held = abort_cause(&streaming, true, None);
        assert!(
            held.starts_with("the player flight stopped following the camera")
                && held
                    .contains("; the world: the title holds game time until the static collision"),
            "{held}"
        );
        assert!(!held.contains("the world is live"), "{held}");
    }

    #[test]
    fn only_a_streaming_pause_alone_can_be_waited_out() {
        let with = |sys_pause, menu_pause, local_player| WorldFlags {
            sys_pause,
            menu_pause,
            local_player,
            ..live_world()
        };
        assert!(with(SYS_PAUSE_STREAMING, 0, 0x1234).streaming_only());
        assert!(!live_world().streaming_only());
        assert!(!with(SYS_PAUSE_STREAMING | 1, 0, 0x1234).streaming_only());
        assert!(!with(1, 0, 0x1234).streaming_only());
        assert!(!with(SYS_PAUSE_STREAMING, 1, 0x1234).streaming_only());
        assert!(!with(SYS_PAUSE_STREAMING, 0, 0).streaming_only());
    }

    /// Flight steps in milliseconds, for the clock tests.
    fn fly(t: u64, waited: Option<u64>, long: Option<u64>) -> ClockStep {
        let ms = Duration::from_millis;
        ClockStep::Fly {
            t: ms(t),
            waited: waited.map(ms),
            long: long.map(ms),
        }
    }

    fn hold(t: u64, long: Option<u64>) -> ClockStep {
        let ms = Duration::from_millis;
        ClockStep::Hold {
            t: ms(t),
            long: long.map(ms),
        }
    }

    fn stop(t: u64, waited: Option<u64>) -> ClockStep {
        let ms = Duration::from_millis;
        ClockStep::Stop {
            t: ms(t),
            waited: waited.map(ms),
        }
    }

    fn streaming_world() -> WorldFlags {
        WorldFlags {
            sys_pause: SYS_PAUSE_STREAMING,
            ..live_world()
        }
    }

    #[test]
    fn the_flight_clock_stops_for_a_streaming_pause_and_flies_on_without_a_jump() {
        let (live, streaming) = (live_world(), streaming_world());
        let t0 = Instant::now();
        let at = |m: u64| t0 + Duration::from_millis(m);
        let mut clock = FlightClock::default();
        assert_eq!(clock.step(t0, at(70), &live), fly(70, None, None));
        assert_eq!(clock.step(t0, at(140), &live), fly(140, None, None));
        // The pause's first frame fixes the flight time until it ends.
        assert_eq!(clock.step(t0, at(210), &streaming), hold(210, None));
        assert_eq!(clock.step(t0, at(280), &streaming), hold(210, None));
        // The first live frame continues from there, then time runs again.
        assert_eq!(clock.step(t0, at(350), &live), fly(210, Some(140), None));
        assert_eq!(clock.step(t0, at(420), &live), fly(280, None, None));
        // A pause of exactly the limit is still waited out, and its frames
        // are not long frames.
        assert_eq!(clock.step(t0, at(490), &streaming), hold(350, None));
        assert_eq!(clock.step(t0, at(2_490), &streaming), hold(350, None));
        assert_eq!(
            clock.step(t0, at(2_490), &live),
            fly(350, Some(2_000), None)
        );
        let ms = Duration::from_millis;
        assert_eq!(
            (clock.holds, clock.held, clock.longest),
            (2, ms(2_140), ms(2_000))
        );
        assert_eq!((clock.shortened, clock.cut), (0, Duration::ZERO));
        assert_eq!(clock.step(t0, at(2_560), &live), fly(420, None, None));
    }

    #[test]
    fn a_long_frame_advances_the_flight_clock_by_the_limit_only() {
        let (live, streaming) = (live_world(), streaming_world());
        let t0 = Instant::now();
        let at = |m: u64| t0 + Duration::from_millis(m);
        let mut clock = FlightClock::default();
        assert_eq!(clock.step(t0, at(70), &live), fly(70, None, None));
        // A 390 ms frame moves the flight by 250 ms, the next ones by their length.
        assert_eq!(clock.step(t0, at(460), &live), fly(320, None, Some(390)));
        assert_eq!(clock.step(t0, at(530), &live), fly(390, None, None));
        // A long frame that begins a pause is shortened too.
        assert_eq!(clock.step(t0, at(930), &streaming), hold(640, Some(400)));
        assert_eq!(clock.step(t0, at(1_000), &live), fly(640, Some(70), None));
        // A frame of exactly the limit is not shortened.
        assert_eq!(clock.step(t0, at(1_250), &live), fly(890, None, None));
        let ms = Duration::from_millis;
        assert_eq!(
            (clock.shortened, clock.cut, clock.longest_frame),
            (2, ms(290), ms(400))
        );
        assert_eq!((clock.holds, clock.held), (1, ms(70)));
        // At 100 km/h the camera moves at most 6.9 m in one frame, so a
        // player 3 m behind it stays within the 12 m it may be from it.
        let step_m = 100.0 / 3.6 * FRAME_ADVANCE_MAX.as_secs_f64();
        assert!(3.0 + step_m < 12.0, "{step_m}");
    }

    #[test]
    fn a_late_first_live_tick_cannot_hide_a_streaming_timeout() {
        let t0 = Instant::now();
        let at = |ms| t0 + Duration::from_millis(ms);
        let mut clock = FlightClock::default();
        assert_eq!(clock.step(t0, at(70), &streaming_world()), hold(70, None));
        let late = clock.step(t0, at(2_071), &live_world());
        assert_eq!(late, stop(70, Some(2_001)));
        assert_eq!((clock.holds, clock.held), (0, Duration::ZERO));
        assert!(!late.finishes(0.070));
        let cause = abort_cause(&live_world(), false, Some(Duration::from_millis(2_001)));
        assert!(
            cause.contains("streaming deadline") && cause.contains("2001 ms"),
            "{cause}"
        );
    }

    #[test]
    fn a_pause_on_the_last_step_requires_a_live_tick_to_finish() {
        let t0 = Instant::now();
        let at = |ms| t0 + Duration::from_millis(ms);
        let mut clock = FlightClock::default();
        let held = clock.step(t0, at(200), &streaming_world());
        assert_eq!(held, hold(200, None));
        assert!(!held.finishes(0.2));
        let resumed = clock.step(t0, at(2_200), &live_world());
        assert_eq!(resumed, fly(200, Some(2_000), None));
        assert!(resumed.finishes(0.2));
        assert!(!resumed.finishes(0.201));
    }

    #[test]
    fn player_inputs_follow_camera_steps_across_pauses_and_long_frames() {
        let t0 = Instant::now();
        let ms = Duration::from_millis;
        let at = |m| t0 + ms(m);
        let mut clock = FlightClock::default();
        let player = InputClock::new(t0, true);
        let ordinary = InputClock::new(t0, false);
        assert_eq!(player.elapsed(t0), Some(Duration::ZERO));
        let held = clock.step(t0, at(70), &streaming_world());
        player.publish(held.t());
        assert_eq!(player.elapsed(at(1_570)), Some(ms(70)));
        let resumed = clock.step(t0, at(2_070), &live_world());
        player.publish(resumed.t());
        // A poll inside the next long frame cannot run ahead of the camera.
        assert_eq!(player.elapsed(at(2_459)), Some(ms(70)));
        let next = clock.step(t0, at(2_460), &live_world());
        assert_eq!(next, fly(320, None, Some(390)));
        player.publish(next.t());
        ordinary.publish(next.t());
        assert_eq!(player.elapsed(at(2_460)), Some(ms(320)));
        assert_eq!(ordinary.elapsed(at(2_460)), Some(ms(2_460)));
    }

    #[test]
    fn the_flight_clock_stops_the_flight_for_a_long_pause_or_any_other_reason() {
        let streaming = streaming_world();
        let menu = WorldFlags {
            menu_pause: 1,
            ..live_world()
        };
        let t0 = Instant::now();
        let at = |m: u64| t0 + Duration::from_millis(m);
        // Longer than the limit: stop, at the held flight time.
        let mut clock = FlightClock::default();
        assert_eq!(clock.step(t0, at(70), &streaming), hold(70, None));
        assert_eq!(clock.step(t0, at(2_070), &streaming), hold(70, None));
        assert_eq!(clock.step(t0, at(2_071), &streaming), stop(70, Some(2_001)));
        // Any other reason stops at once, during a pause too.
        let mut clock = FlightClock::default();
        assert_eq!(clock.step(t0, at(70), &menu), stop(70, None));
        let mut clock = FlightClock::default();
        assert_eq!(clock.step(t0, at(70), &streaming), hold(70, None));
        let both = WorldFlags {
            menu_pause: 1,
            ..streaming
        };
        assert_eq!(clock.step(t0, at(170), &both), stop(70, Some(100)));
        // Stopping counts no pause as waited out.
        assert_eq!((clock.holds, clock.held), (0, Duration::ZERO));
    }

    /// Asked for, depth of field is off only where the frame hook went in: a hook that failed
    /// leaves the menu's own switch live (no "elsewhere" note).
    #[test]
    fn dof_is_off_only_with_the_hook_in_place() {
        let settled = |requested: bool, hooked: Result<(), String>| dof_off(requested, hooked.is_ok());
        assert!(settled(true, Ok(())));
        assert!(!settled(true, Err("prologue changed".to_owned())));
        assert!(!settled(false, Ok(())));
        assert!(!settled(false, Err("prologue changed".to_owned())));
    }

    #[test]
    fn disable_dof_requires_explicit_opt_in() {
        for value in ["1", " on ", "ON", "TrUe", " true\n"] {
            assert!(disable_dof_requested(value), "{value:?}");
        }
        for value in ["", " ", "0", "off", "false", "yes", "2", "ture", "onn", "1.0"] {
            assert!(!disable_dof_requested(value), "{value:?}");
        }
    }

    #[test]
    fn frame_build_and_dof_fields_are_scoped() {
        assert!(larp_game::identify(FRAME_BUILD).is_some());
        let mut frame = [0xffu8; 0xb0];
        let mut manager = [1u32; DOF_MGR_MODE_OFF / 4 + 2];
        let manager_address = manager.as_mut_ptr() as usize;
        // The frame must be neutral even before the manager is initialized.
        unsafe { neutralize_dof(0, frame.as_mut_ptr()) };
        let without_manager = frame;
        unsafe { neutralize_dof(manager_address, frame.as_mut_ptr()) };
        assert_eq!(frame, without_manager);
        assert_eq!(&frame[..0x60], &[0xff; 0x60]);
        assert_eq!(&frame[0x60..0x64], &1.5f32.to_le_bytes());
        assert_eq!(&frame[0x68..0x6c], &100_000_000f32.to_le_bytes());
        assert_eq!(&frame[0x70..0x74], &1.0f32.to_le_bytes());
        assert_eq!(&frame[0x74..0xa0], &[0; 44]);
        assert_eq!(&frame[0xa0..0xa4], &[0xff; 4]);
        assert_eq!(&frame[0xa4..0xa6], &(!FLAG_SHALLOW_DOF).to_le_bytes());
        assert_eq!(&frame[0xa6..], &[0xff; 10]);
        assert_eq!(&manager[DOF_MGR_MODE_OFF / 4 - 1..], &[1, 0, 1]);
    }

    #[test]
    fn boot_skip_is_scoped_to_known_scripts_during_startup() {
        assert_eq!(STORY000_THREAD, joaat32_lower("story000"));
        assert!(boot_thread(STORY000_THREAD, 6, 2, false));
        assert!(boot_thread(INTRO_THREAD, 24, 2, false));
        assert!(!boot_thread(INTRO_THREAD, 24, 2, true));
        assert!(!boot_thread(0x1234_5678, 6, 2, false));
        assert!(!boot_thread(STORY000_THREAD, 0, 2, false));
        assert!(!boot_thread(STORY000_THREAD, 6, 5, false));
        assert!(!boot_thread(STORY000_THREAD, 6, 2, true));
    }

    #[test]
    fn detail_capture_rejects_bad_windows_and_keeps_distinct_names() {
        let path = "wp 1 1 2\nwp 2 3 4\nduration_s 5\n";
        for pair in ["-1 1", "3 3", "2 1", "1 5.1", "0 NaN"] {
            assert!(FlightRoute::parse(&format!("{path}capture_window_s {pair}")).is_err());
        }
        assert!(FlightRoute::parse(&format!("{path}capture_window_s 0 5")).is_ok());
        assert_eq!(sample_name(5.0, 5.0), "bench-t05s");
        assert_ne!(sample_name(1.05, 0.05), sample_name(1.10, 0.05));
        for n in 1..=600 {
            let time = n as f64 * 0.1;
            let next = next_capture_time(time, 0.1);
            assert!(next > time);
            assert!((next - time - 0.1).abs() < 1e-10);
        }
        assert_eq!(next_capture_time(3.21, 1.0), 4.0);
    }

    #[test]
    fn gameplay_defaults_to_no_script_or_camera_edits() {
        let control = "mode gameplay";
        let route = FlightRoute::parse(control).unwrap();
        assert!(route.native == Some(NativeMode::Walk) && !route.skip_cutscenes && !route.disable_dof);
        assert!(route.fov_deg.is_none() && route.waypoints.is_empty());
        for setting in [
            "wp 1 1 2", "hover spot 1 1 2 3 4 5", "disable_dof true", "fov 58",
            "speed_kmh 100", "time_of_day 15:00", "weather sunny", "min_travel_m 0",
        ] {
            assert!(FlightRoute::parse(&format!("{control}\n{setting}")).is_err());
        }
    }

    #[test]
    fn play_needs_a_place_and_leaves_the_rest_to_the_title() {
        let text = "mode play\nname n\nspawn -410 311 4\ntime_of_day 22:00\n";
        let route = FlightRoute::parse(text).unwrap();
        assert_eq!(route.spawn, Some(Vec3::new(-410.0, 311.0, 4.0)));
        assert_eq!(route.time_of_day, Some((22, 0)));
        assert!(!route.auto_exit && route.skip_cutscenes && route.fov_deg.is_none());
        assert!(!route.player_flight && route.waypoints.is_empty());
        for bad in [
            "mode play\n",
            "spawn 1 2 3\nhover a 1 2 3 0 0 1\n",
            "mode gameplay\nspawn 1 2 3\n",
            "mode play\nspawn 1 2 3\nwp 1 2 3\n",
            "mode play\nspawn 1 2 3\nweather am_clear\n",
            "mode play\nspawn 1 2 3\nskip_cutscenes false\n",
            "mode play\nspawn 1 2 3\nwarmup_s 0\n",
            "mode play\nspawn 1 2 nan\n",
        ] {
            assert!(FlightRoute::parse(bad).is_err(), "{bad}");
        }
    }

    #[test]
    fn observe_only_when_requested() {
        let path = "wp 1 1 2\nwp 2 3 4";
        assert!(!FlightRoute::parse(path).unwrap().trace_positions);
        assert!(FlightRoute::parse(&format!("trace_positions true\n{path}")).unwrap().trace_positions);
    }

    #[test]
    fn sector_world_pos_round_trips_across_quadrants() {
        let cases = [
            Vec3::new(0.0, 0.0, 0.0),
            Vec3::new(31.99, -31.99, 20.5),
            Vec3::new(32.0, -32.0, 0.0),
            Vec3::new(1248.75, -2499.125, 42.3),
            Vec3::new(-5123.5, 4096.25, 19.8),
        ];
        for p in cases {
            let packed = pack_world_pos(p);
            assert!(packed[0].abs() < SECTOR_SIZE, "lx out of sector bounds: {}", packed[0]);
            assert!(packed[1].abs() < SECTOR_SIZE, "ly out of sector bounds: {}", packed[1]);
            let back = unpack_world_pos(packed);
            assert!((back.x - p.x).abs() < 1e-4, "x mismatch: {back:?} vs {p:?}");
            assert!((back.y - p.y).abs() < 1e-4, "y mismatch: {back:?} vs {p:?}");
            assert!((back.z - p.z).abs() < 1e-5, "z mismatch: {back:?} vs {p:?}");
        }
    }

    #[test]
    fn basis_is_orthonormal_and_right_handed() {
        for yaw in [-180.0f32, -90.0, -35.0, 0.0, 45.0, 120.0] {
            for pitch in [-30.0f32, -7.0, 0.0, 15.0] {
                let dir = dir_from_yaw_pitch_deg(yaw, pitch);
                let (r, f, u) = build_basis(dir);
                assert!((r.len() - 1.0).abs() < 1e-5);
                assert!((f.len() - 1.0).abs() < 1e-5);
                assert!((u.len() - 1.0).abs() < 1e-5);
                assert!(r.dot(f).abs() < 1e-5);
                assert!(r.dot(u).abs() < 1e-5);
                assert!(f.dot(u).abs() < 1e-5);
                let rx_f = r.cross(f);
                assert!(rx_f.dist(u) < 1e-5, "must be right-handed R x F = U");
                assert!(r.z.abs() < 1e-5, "horizon must stay level (roll = 0)");
            }
        }
    }

    #[test]
    fn arc_spline_maintains_constant_100_kmh_speed() {
        let wps = vec![
            Waypoint { pos: Vec3::new(0.0, 0.0, 20.0), look_at: None },
            Waypoint { pos: Vec3::new(250.0, 120.0, 22.0), look_at: None },
            Waypoint { pos: Vec3::new(500.0, 350.0, 21.0), look_at: None },
            Waypoint { pos: Vec3::new(820.0, 520.0, 20.0), look_at: None },
        ];
        let sp = ArcSpline::build(&wps).unwrap();
        let speed_mps = 100.0 / 3.6; // 27.777778 m/s
        assert!(sp.total_len() > speed_mps * 30.0);
        let dt = 0.5;
        let mut prev = sp.sample_pos(0.0);
        for step in 1..=60 {
            let s = speed_mps * (step as f64 * dt);
            let cur = sp.sample_pos(s);
            let measured_speed = f64::from(cur.dist(prev)) / dt;
            assert!(
                (measured_speed - speed_mps).abs() < 0.25,
                "step {step}: speed {measured_speed:.3} m/s diverged from {speed_mps:.3} m/s"
            );
            prev = cur;
        }
    }

    #[test]
    fn a_stop_cuts_only_to_another_view() {
        let route = FlightRoute::parse(
            "name r\nhover a -503.0 -645.0 16.0 -90 -14 26\nhover b -503.0 -645.0 16.0 -90 -14 3.0\n\
             hover c -503.0 -645.0 16.0 -89 -14 3.0\nhover d -440.0 -25.0 5.5 -89 -14 3.0\n",
        )
        .unwrap();
        let same = |i: usize| route.hovers[i + 1].same_view(&route.hovers[i]);
        assert_eq!([same(0), same(1), same(2)], [true, false, false]);
    }

    #[test]
    fn route_parser_handles_flight_and_hover_scripts() {
        let flight = r#"
            # Test 30s route
            name vice_city_test
            warmup_s 6.0
            duration_s 30.0
            speed_kmh 100.0
            fov 60.0
            pitch_deg -8.0
            time_of_day 14:30
            weather am_clear
            auto_exit true
            wp 100.0 200.0 25.0
            wp 500.0 600.0 25.0
            wp 900.0 1000.0 25.0
        "#;
        let r = FlightRoute::parse(flight).unwrap();
        assert_eq!(r.name, "vice_city_test");
        assert_eq!(r.time_of_day, Some((14, 30)));
        assert_eq!(r.weather.as_deref(), Some("am_clear"));
        assert_eq!(r.waypoints.len(), 3);
        assert_eq!(joaat32_lower("am_clear"), 0xCF3A_0F21);
        assert_eq!(joaat32_lower("AM_CLEAR"), 0xCF3A_0F21);
        assert_eq!(joaat32_lower("sunny"), 0x614A_1F91);
        assert_eq!(joaat32_lower("am_sunny"), 0x57F5_3C65);
        assert!(is_dry_weather_name("am_clear"));
        assert!(!is_dry_weather_name("am_heavyrain"));
        assert!(!is_dry_weather_name("thunderstorm"));
        assert!(ArcSpline::build(&r.waypoints).is_ok());

        let hover = "name scout\nhover downtown 10.0 20.0 30.0 45.0 -10.0 4.0\n";
        let h = FlightRoute::parse(hover).unwrap();
        assert_eq!(h.hovers.len(), 1);
        assert_eq!(h.hovers[0].label, "downtown");

        assert!(FlightRoute::parse("name empty\n").is_err());
        assert!(FlightRoute::parse("time_of_day 25:00\nwp 0 0 0\nwp 1 1 1\n").is_err());
    }
}
