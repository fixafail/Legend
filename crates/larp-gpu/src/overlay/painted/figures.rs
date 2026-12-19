// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! What the performance panels show, gathered on their own thread.
//!
//! The frame's side ([`note`]) is one clock reading and a few plain stores
//! into a ring of the last frames' times: no lock, no allocation, no system
//! query. Everything else (the lows, the memory, the processor's load, the
//! names of the parts) is read twice a second by the thread that paints,
//! from counts kept elsewhere and plain system queries.

use std::sync::OnceLock;
use std::sync::atomic::{AtomicU32, AtomicU64, Ordering::{Acquire, Relaxed, Release}};
use std::time::{Duration, Instant};

use crate::hostmem::{Place, Pool};

/// The frames' times kept, in microseconds: a minute at 273 frames a second.
const RING: usize = 1 << 14;
/// What the rate and the frame time are over.
const RATE_OVER_MS: f32 = 1000.0;
/// What the lows, the percentile and the longest frame are over.
const LOWS_OVER_MS: f32 = 60_000.0;
/// What the graph shows.
pub(super) const GRAPH_OVER_MS: f32 = 8_000.0;
/// After the panel opens, frames are not counted into the lows for this
/// long (the first ones after a load or a switch are not the usual ones).
const WARM_US: u64 = 2_000_000;

static TIMES: [AtomicU32; RING] = [const { AtomicU32::new(0) }; RING];
/// Frames noted since the start; the first one of this showing of the
/// panel, and the first one that counts into the lows.
static NOTED: AtomicU64 = AtomicU64::new(0);
static FIRST: AtomicU64 = AtomicU64::new(0);
static COUNTED: AtomicU64 = AtomicU64::new(0);
/// When this showing began and when the last frame was noted, in
/// microseconds of [`clock`]. Written by the presenting thread alone.
static BEGAN: AtomicU64 = AtomicU64::new(0);
static LAST: AtomicU64 = AtomicU64::new(0);
static SESSION: AtomicU32 = AtomicU32::new(u32::MAX);

fn clock() -> u64 {
    static START: OnceLock<Instant> = OnceLock::new();
    START.get_or_init(Instant::now).elapsed().as_micros() as u64
}

/// One of the title's frames reached the host's present while a panel shows,
/// in the `session`th showing: shown again after being off, it starts anew.
pub(super) fn note(session: u32) {
    note_at(session, clock());
}

fn note_at(session: u32, now: u64) {
    let last = LAST.swap(now, Relaxed);
    let noted = NOTED.load(Relaxed);
    if SESSION.swap(session, Relaxed) != session {
        BEGAN.store(now, Relaxed);
        FIRST.store(noted, Release);
        COUNTED.store(noted, Release);
        return;
    }
    TIMES[noted as usize % RING].store(now.saturating_sub(last).min(u64::from(u32::MAX)) as u32, Relaxed);
    if now.saturating_sub(BEGAN.load(Relaxed)) < WARM_US {
        COUNTED.store(noted + 1, Release);
    }
    NOTED.store(noted + 1, Release);
}

/// The frames' times noted from `from` on, newest first, in milliseconds.
fn newest(from: u64) -> impl Iterator<Item = f32> {
    let noted = NOTED.load(Acquire);
    // (The oldest in the ring may be written over while it is read: a few are left out.)
    let from = from.max(noted.saturating_sub(RING as u64 - 64));
    (from..noted).rev().map(|i| TIMES[i as usize % RING].load(Relaxed) as f32 / 1000.0)
}

/// `times` up to the one that fills `over` milliseconds.
fn within(times: impl Iterator<Item = f32>, over: f32) -> Vec<f32> {
    let mut sum = 0.0;
    times
        .take_while(|ms| {
            let more = sum < over;
            sum += ms;
            more
        })
        .collect()
}

/// The last minute's frames.
#[derive(Clone, Copy, Debug, PartialEq)]
pub(super) struct Minute {
    /// The mean time of all of them.
    pub(super) mean: f32,
    /// The mean time of the slowest hundredth and of the slowest thousandth
    /// ([`super::super::perf::frame_lows`]), and the longest.
    pub(super) low1: f32,
    pub(super) low01: f32,
    pub(super) longest: f32,
    /// The time 99 of 100 stay under.
    pub(super) p99: f32,
}

impl Minute {
    /// None under 100 frames: a hundredth of fewer is not one.
    fn of(mut times: Vec<f32>) -> Option<Minute> {
        let [low1, low01, longest] = super::super::perf::frame_lows(times.iter().copied())?;
        let mean = times.iter().sum::<f32>() / times.len() as f32;
        let at = (times.len() * 99).div_ceil(100) - 1;
        let p99 = *times.select_nth_unstable_by(at, f32::total_cmp).1;
        Some(Minute { mean, low1, low01, longest, p99 })
    }
}

/// What holds the frame rate back, as far as the card's idle time and the
/// rate tell.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Bound {
    Gpu,
    Cpu,
    /// The card waits and the rate sits at one of the title's caps or a screen's.
    Cap,
}

impl Bound {
    pub(super) fn name(self) -> &'static str {
        match self {
            Bound::Gpu => "GPU-bound",
            Bound::Cpu => "CPU-bound",
            Bound::Cap => "FPS cap",
        }
    }

    /// `busy`: the card's busy share of the last second in percent; `screens`: how often a second
    /// the screens there are show a picture.
    fn of(busy: Option<f32>, fps: f32, screens: &[f32]) -> Option<Bound> {
        let busy = busy?;
        if fps <= 0.0 {
            return None;
        }
        Some(if busy >= 95.0 {
            Bound::Gpu
        } else if [30.0f32, 40.0, 60.0].into_iter().chain(screens.iter().flat_map(|&hz| caps(hz))).any(|cap| (fps - cap).abs() <= cap * 0.015) {
            Bound::Cap
        } else {
            Bound::Cpu
        })
    }
}

/// Where a screen of `hz` holds the rate: at its own with vertical sync, at half of it when a
/// frame misses its turn, and a little under it with Reflex (hz - hz² / 3600).
fn caps(hz: f32) -> [f32; 3] {
    [hz, hz / 2.0, hz - hz * hz / 3600.0]
}

/// How often a second each screen in use shows a picture.
fn screens() -> Vec<f32> {
    use windows_sys::Win32::Graphics::Gdi::*;
    let mut rates = Vec::new();
    // SAFETY: plain questions answered into structures that say their size.
    unsafe {
        let mut device = DISPLAY_DEVICEW { cb: size_of::<DISPLAY_DEVICEW>() as u32, ..std::mem::zeroed() };
        let mut n = 0;
        while n < 16 && EnumDisplayDevicesW(std::ptr::null(), n, &mut device, 0) != 0 {
            n += 1;
            let mut mode = DEVMODEW { dmSize: size_of::<DEVMODEW>() as u16, ..std::mem::zeroed() };
            let used = device.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP != 0;
            // (0 and 1 stand for a rate Windows does not know.)
            if used && EnumDisplaySettingsW(device.DeviceName.as_ptr(), ENUM_CURRENT_SETTINGS, &mut mode) != 0 && mode.dmDisplayFrequency > 1 {
                rates.push(mode.dmDisplayFrequency as f32);
            }
        }
    }
    rates
}

/// One part of the card's memory in the pools' bar.
#[derive(Clone, Debug, PartialEq)]
pub(super) struct Part {
    pub(super) name: &'static str,
    pub(super) bytes: u64,
    pub(super) color: super::glass::Rgb,
}

/// The card's memory by the system's count and the layer's pools.
#[derive(Clone, Debug, Default)]
pub(super) struct Vram {
    pub(super) used: u64,
    pub(super) budget: u64,
    /// The card's whole memory (0: not told).
    pub(super) card: u64,
    /// In the order they are always shown in.
    pub(super) parts: Vec<Part>,
}

/// The PC's memory: what the game holds of it and has committed, and what is
/// in use of all there is.
#[derive(Clone, Copy, Debug, Default)]
pub(super) struct Ram {
    pub(super) game: u64,
    pub(super) commit: u64,
    pub(super) used: u64,
    pub(super) total: u64,
}

/// What the larger panels show beside the rates.
#[derive(Clone, Debug, Default)]
pub(super) struct Detail {
    pub(super) vram: Option<Vram>,
    pub(super) ram: Option<Ram>,
    /// The processor's load in percent: the game's and the whole system's.
    pub(super) cpu: Option<[f32; 2]>,
    /// Host pipelines: there, being made, waiting.
    pub(super) pipelines: [u64; 3],
    /// Shaders found in the cache.
    pub(super) cached: u64,
    /// The title's render size (while an upscaler of ours answers) and the
    /// output's.
    pub(super) render: Option<(u32, u32)>,
    pub(super) output: (u32, u32),
    /// What is on: the upscaler, frame generation, Reflex, HDR.
    pub(super) badges: Vec<String>,
    pub(super) uptime_s: u64,
}

/// The figures of a moment.
#[derive(Clone, Debug, Default)]
pub(super) struct Figures {
    /// The title's frame rate and frame time over the last second (0: none
    /// yet).
    pub(super) fps: f32,
    pub(super) frame_ms: f32,
    pub(super) minute: Option<Minute>,
    /// The rate the screen shows while frames are generated.
    pub(super) screen_fps: Option<f32>,
    /// Draws and dispatches left out and shaders not found in the cache,
    /// since the start.
    pub(super) drops: u64,
    pub(super) misses: u64,
    /// The card's busy share in percent, and the megabytes a frame copies.
    pub(super) busy: Option<f32>,
    pub(super) copied_mb: Option<f32>,
    pub(super) bound: Option<Bound>,
    /// The last frames' times, oldest first ([`GRAPH_OVER_MS`] of them).
    pub(super) graph: Vec<f32>,
    pub(super) detail: Detail,
}

/// What the PC is made of, asked for once.
#[derive(Clone, Debug, Default)]
pub(super) struct Specs {
    pub(super) gpu: String,
    pub(super) cpu: String,
    pub(super) console: &'static str,
    pub(super) build: String,
}

/// The least time a rate is figured over.
const LEAST: Duration = Duration::from_millis(250);

/// Reads the figures, keeping what rates are figured from.
#[derive(Default)]
pub(super) struct Reader {
    /// The presents' count and when it was read.
    presents: Option<(Instant, u64)>,
    /// The presents a second there were then.
    shown: Option<f32>,
    processor: Option<Processor>,
    /// The processor's load there was then: the game's part and the whole, 0 to 1.
    load: Option<[f32; 2]>,
    /// [`screens`], asked again every few seconds.
    screens: Option<(Instant, Vec<f32>)>,
}

/// The processor time spent so far, in 100 ns: by the game, by the whole
/// system and of that idle; and when it was read.
#[derive(Clone, Copy)]
struct Processor {
    at: Instant,
    game: u64,
    system: u64,
    idle: u64,
}

impl Processor {
    fn now() -> Option<Processor> {
        use windows_sys::Win32::Foundation::FILETIME;
        use windows_sys::Win32::System::Threading::{GetCurrentProcess, GetProcessTimes, GetSystemTimes};
        let (mut none, mut kernel, mut user) = (FILETIME::default(), FILETIME::default(), FILETIME::default());
        let (mut idle, mut all_kernel, mut all_user) = (FILETIME::default(), FILETIME::default(), FILETIME::default());
        let mut ended = FILETIME::default();
        // SAFETY: our own process; each call fills structures of ours.
        let told = unsafe {
            GetProcessTimes(GetCurrentProcess(), &mut none, &mut ended, &mut kernel, &mut user) != 0
                && GetSystemTimes(&mut idle, &mut all_kernel, &mut all_user) != 0
        };
        let ticks = |t: FILETIME| u64::from(t.dwHighDateTime) << 32 | u64::from(t.dwLowDateTime);
        // (The system's kernel time holds the idle time.)
        told.then(|| Processor {
            at: Instant::now(),
            game: ticks(kernel) + ticks(user),
            system: ticks(all_kernel) + ticks(all_user),
            idle: ticks(idle),
        })
    }

    /// The load since `before`: the game's and the system's, in percent of
    /// all processors together.
    fn since(self, before: Processor) -> Option<[f32; 2]> {
        let all = self.system.saturating_sub(before.system);
        if all == 0 || self.at <= before.at {
            return None;
        }
        let share = |part: u64| (part as f32 / all as f32 * 100.0).clamp(0.0, 100.0);
        Some([
            share(self.game.saturating_sub(before.game)),
            share(all.saturating_sub(self.idle.saturating_sub(before.idle))),
        ])
    }
}

impl Reader {
    /// The figures now; the larger panels' with `detail`.
    pub(super) fn read(&mut self, detail: bool) -> Figures {
        use super::super::perf;
        let first = FIRST.load(Acquire);
        let second = within(newest(first), RATE_OVER_MS);
        let sum: f32 = second.iter().sum();
        let (fps, frame_ms) =
            if sum > 0.0 { (second.len() as f32 * 1000.0 / sum, sum / second.len() as f32) } else { (0.0, 0.0) };
        let (each, name, _, streamline) = perf::generation();
        let presents = perf::presents();
        let now = Instant::now();
        // (A rate over a few milliseconds, as when the size was just changed, is not one: the
        // last one stands.)
        match self.presents {
            Some((at, _)) if now.duration_since(at) < LEAST => {}
            before => {
                self.shown = before.map(|(at, count)| presents.saturating_sub(count) as f32 / now.duration_since(at).as_secs_f32());
                self.presents = Some((now, presents));
            }
        }
        let screen_fps = match self.shown {
            _ if each < 2 || fps <= 0.0 => None,
            // (Through Streamline our presents are the title's: the generated ones are its own.)
            _ if streamline => Some(fps * each as f32),
            shown => shown,
        };
        let [busy, copied_mb] = perf::card_second();
        if self.screens.as_ref().is_none_or(|s| s.0.elapsed() > Duration::from_secs(10)) {
            self.screens = Some((now, screens()));
        }
        let mut f = Figures {
            fps,
            frame_ms,
            minute: Minute::of(within(newest(first.max(COUNTED.load(Acquire))), LOWS_OVER_MS)),
            screen_fps,
            drops: crate::draw::dropped_total() + crate::list::indirect_dropped_total(),
            misses: crate::shader_cache::counts().1,
            busy,
            copied_mb,
            bound: Bound::of(busy, fps, &self.screens.as_ref().expect("asked above").1),
            ..Figures::default()
        };
        if !detail {
            (self.processor, self.load) = (None, None);
            return f;
        }
        f.graph = within(newest(first), GRAPH_OVER_MS);
        f.graph.reverse();
        f.detail = self.detail(each, name);
        f
    }

    fn detail(&mut self, each: u32, generator: &str) -> Detail {
        if self.processor.as_ref().is_none_or(|p| p.at.elapsed() >= LEAST) {
            let processor = Processor::now();
            let before = std::mem::replace(&mut self.processor, processor);
            self.load = processor.zip(before).and_then(|(now, before)| now.since(before));
        }
        let cpu = self.load;
        let [made, loaded, making, waiting] = crate::pipeline::host_counts();
        let mut badges = Vec::new();
        let upscaler = crate::dlss::upscaler();
        let name = match upscaler {
            crate::dlss::DLSS => "DLSS",
            crate::dlss::FSR => "FSR",
            crate::dlss::DITTO => "DittoSR",
            _ => "",
        };
        if !name.is_empty() {
            badges.push(name.to_owned());
        }
        if each > 1 {
            badges.push(format!("{generator} FG x{each}").trim_start().to_owned());
        }
        match crate::reflex::running() {
            crate::reflex::Mode::Off => {}
            crate::reflex::Mode::On => badges.push("Reflex".to_owned()),
            crate::reflex::Mode::Boost => badges.push("Reflex Boost".to_owned()),
        }
        if crate::hdr::hdr_active() {
            badges.push("HDR10".to_owned());
        }
        let [rw, rh, ..] = crate::dlss::last_sizes();
        Detail {
            vram: vram(),
            ram: ram(),
            cpu,
            pipelines: [made + loaded, making, waiting.saturating_sub(making)],
            cached: crate::shader_cache::counts().0,
            render: (!name.is_empty() && rw > 0 && rh > 0).then_some((rw, rh)),
            output: super::output(),
            badges,
            uptime_s: clock() / 1_000_000,
        }
    }
}

fn ram() -> Option<Ram> {
    use windows_sys::Win32::System::SystemInformation::{GlobalMemoryStatusEx, MEMORYSTATUSEX};
    let [game, commit, _, _] = crate::cardmem::host_memory_mb();
    let mut all = MEMORYSTATUSEX { dwLength: size_of::<MEMORYSTATUSEX>() as u32, ..Default::default() };
    // SAFETY: a structure of ours with its size in it.
    let told = unsafe { GlobalMemoryStatusEx(&mut all) } != 0;
    told.then(|| Ram {
        game: game.unwrap_or(0) << 20,
        commit: commit.unwrap_or(0) << 20,
        used: all.ullTotalPhys.saturating_sub(all.ullAvailPhys),
        total: all.ullTotalPhys,
    })
}

/// The pools with a colour of their own, in the order they are always shown
/// in: a colour stays with its pool, and neighbours in this order can be
/// told apart by the colour-blind too. The other pools are small and go
/// together.
const COLOURED: [(Pool, super::glass::Rgb); 8] = [
    (Pool::Streamed, [0xE2, 0x5D, 0x1D]),
    (Pool::Textures, [0x45, 0xA9, 0xCC]),
    (Pool::Geometry, [0x96, 0x57, 0x26]),
    (Pool::RayTracing, [0x88, 0x96, 0xDC]),
    (Pool::Copies, [0xB0, 0x9B, 0x49]),
    (Pool::FedHeap, [0x42, 0xA3, 0xEC]),
    (Pool::AliasPool, [0x08, 0x94, 0x28]),
    (Pool::FrameGen, [0x3A, 0x74, 0xE3]),
];
pub(super) const SMALLER: super::glass::Rgb = [0xC3, 0xC8, 0xD8];
const FREE: super::glass::Rgb = [0x8E, 0x96, 0xB0];
const UNNAMED: super::glass::Rgb = [0x66, 0x6E, 0x8A];
/// A pool with less than this on the card goes with the smaller ones.
const PART_LEAST: u64 = 64 << 20;

fn vram() -> Option<Vram> {
    let host = crate::host::host_if_initialized()?;
    let [own, _] = host.video_memory_groups()?;
    let account = crate::hostmem::now();
    let held: Vec<(Pool, u64)> = account.largest(Place::Card);
    let free = account.free[Place::Card as usize];
    Some(Vram { used: own[1], budget: own[0], card: host.adapter_memory(), parts: parts(&held, free, own[1]) })
}

/// The parts of the pools' bar: the larger pools in their order, the rest of
/// them together, the free space of the layer's heaps, and what the system
/// counts past all that (`used` less what the pools name).
fn parts(held: &[(Pool, u64)], free: u64, used: u64) -> Vec<Part> {
    let own = |pool: Pool| held.iter().find(|h| h.0 == pool).map_or(0, |h| h.1);
    let mut parts: Vec<Part> = COLOURED
        .iter()
        .map(|&(pool, color)| Part { name: pool.name(), bytes: own(pool), color })
        .filter(|p| p.bytes >= PART_LEAST)
        .collect();
    let all: u64 = held.iter().map(|h| h.1).sum();
    let smaller = all - parts.iter().map(|p| p.bytes).sum::<u64>();
    let text = larp_core::i18n::text;
    parts.extend([
        Part { name: text("perf.smaller_pools"), bytes: smaller, color: SMALLER },
        Part { name: text("perf.heaps_free"), bytes: free, color: FREE },
        Part { name: text("perf.unnamed_vram"), bytes: used.saturating_sub(all + free), color: UNNAMED },
    ]);
    parts.retain(|p| p.bytes > 0);
    parts
}

/// What the PC is made of; the card only once the host device is there.
pub(super) fn specs() -> Specs {
    static PC: OnceLock<(String, String)> = OnceLock::new();
    static CARD: OnceLock<String> = OnceLock::new();
    let (cpu, build) = PC.get_or_init(|| (processor_line(), build_line())).clone();
    let gpu = CARD.get().cloned().unwrap_or_else(|| {
        let Some(host) = crate::host::host_if_initialized() else { return String::new() };
        let mut line = tidy(host.adapter_name());
        if host.adapter_memory() > 0 {
            line.push_str(&format!(" · {:.0} GB", host.adapter_memory() as f64 / f64::from(1u32 << 30)));
        }
        if let Some(v) = host.nvidia_driver_version() {
            line.push_str(&format!(" · {}.{:02}", v / 100, v % 100));
        }
        CARD.get_or_init(|| line).clone()
    });
    Specs { gpu, cpu, console: crate::console::current().name(), build }
}

/// The commit the program was built from, as the log's first line says it.
fn build_line() -> String {
    larp_core::runinfo::get("larp")
        .and_then(|fact| fact.split("commit ").nth(1).map(|c| c.trim().chars().take(8).collect()))
        .unwrap_or_default()
}

/// The processor's name, its cores and threads, and the PC's memory.
fn processor_line() -> String {
    let mut line = processor_name().map_or_else(|| "CPU".to_owned(), |name| tidy(&name));
    let (cores, threads) = processor_counts();
    match (cores, threads) {
        (0, 0) => {}
        (0, t) => line.push_str(&format!(" · {t}T")),
        (c, t) => line.push_str(&format!(" · {c}C/{t}T")),
    }
    if let Some(ram) = ram() {
        line.push_str(&format!(" · {:.0} GB RAM", ram.total as f64 / f64::from(1u32 << 30)));
    }
    line
}

/// A part's name without what every such name says: "(R)", "(TM)",
/// "8-Core Processor", "CPU @ 4.20GHz".
fn tidy(name: &str) -> String {
    let name = name.replace("(R)", "").replace("(TM)", "").replace("(tm)", "");
    let name = name.split(" @ ").next().unwrap_or_default();
    name.split_whitespace()
        .filter(|word| !matches!(*word, "CPU" | "Processor") && !word.ends_with("-Core"))
        .collect::<Vec<_>>()
        .join(" ")
}

/// The processor's name as it gives it (CPUID's brand string).
#[cfg(target_arch = "x86_64")]
fn processor_name() -> Option<String> {
    use std::arch::x86_64::__cpuid;
    if __cpuid(0x8000_0000).eax < 0x8000_0004 {
        return None;
    }
    let bytes: Vec<u8> = (0x8000_0002u32..=0x8000_0004)
        .flat_map(|leaf| {
            let r = __cpuid(leaf);
            [r.eax, r.ebx, r.ecx, r.edx]
        })
        .flat_map(u32::to_le_bytes)
        .take_while(|&b| b != 0)
        .collect();
    Some(String::from_utf8_lossy(&bytes).trim().to_owned()).filter(|name| !name.is_empty())
}

#[cfg(not(target_arch = "x86_64"))]
fn processor_name() -> Option<String> {
    None
}

/// The PC's cores and the processors the system runs threads on (0: not
/// told).
fn processor_counts() -> (u32, u32) {
    use windows_sys::Win32::System::SystemInformation::{GetLogicalProcessorInformationEx, RelationProcessorCore};
    use windows_sys::Win32::System::Threading::{ALL_PROCESSOR_GROUPS, GetActiveProcessorCount};
    // SAFETY: a plain query.
    let threads = unsafe { GetActiveProcessorCount(ALL_PROCESSOR_GROUPS) };
    let mut bytes = 0u32;
    // SAFETY: with no buffer the call only says how many bytes it needs.
    unsafe { GetLogicalProcessorInformationEx(RelationProcessorCore, std::ptr::null_mut(), &mut bytes) };
    // (Of u64, for the records' alignment.)
    let mut records = vec![0u64; (bytes as usize).div_ceil(8)];
    // SAFETY: a buffer of at least the bytes it asked for.
    let told = bytes > 0
        && unsafe { GetLogicalProcessorInformationEx(RelationProcessorCore, records.as_mut_ptr().cast(), &mut bytes) } != 0;
    if !told {
        return (0, threads);
    }
    // Each record: its kind (u32), its size in bytes (u32), and so on; one a core.
    let (mut at, mut cores) = (0usize, 0u32);
    while at + 8 <= bytes as usize {
        let size = (records[at / 8] >> 32) as usize;
        if size < 8 || !size.is_multiple_of(8) {
            break;
        }
        (at, cores) = (at + size, cores + 1);
    }
    (cores, threads)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The ring is the process's: the tests that write it take turns.
    static TURN: std::sync::Mutex<()> = std::sync::Mutex::new(());

    #[test]
    fn a_showing_starts_anew_and_its_first_two_seconds_count_into_no_low() {
        let _turn = TURN.lock().unwrap_or_else(|e| e.into_inner());
        let mut now = 1_000_000_000u64;
        note_at(70_001, now);
        let first = FIRST.load(Relaxed);
        assert_eq!(newest(first).count(), 0, "the first frame has no time yet");
        for _ in 0..50 {
            now += 20_000;
            note_at(70_001, now);
        }
        // A second of them: shown as the rate, not counted into the lows.
        assert_eq!(newest(first).count(), 50);
        assert!(newest(first).all(|ms| ms == 20.0));
        assert_eq!(newest(COUNTED.load(Relaxed)).count(), 0);
        for _ in 0..150 {
            now += 20_000;
            note_at(70_001, now);
        }
        assert_eq!(newest(first).count(), 200);
        assert_eq!(newest(COUNTED.load(Relaxed)).count(), 101, "from two seconds on");
        // Off and on again: nothing of before.
        now += 5_000_000;
        note_at(70_002, now);
        assert_eq!(newest(FIRST.load(Relaxed)).count(), 0);
        now += 10_000;
        note_at(70_002, now);
        assert_eq!(newest(FIRST.load(Relaxed)).collect::<Vec<_>>(), [10.0]);
    }

    /// Painted again at once, as when the size was changed, the panel keeps the load it had: none
    /// is figured over a few milliseconds.
    #[test]
    fn no_rate_is_over_a_few_milliseconds() {
        let mut reader = Reader::default();
        reader.detail(1, "");
        let first = reader.processor.expect("Windows says").at;
        reader.load = Some([31.0, 38.0]);
        assert_eq!(reader.detail(1, "").cpu, Some([31.0, 38.0]));
        assert_eq!(reader.processor.unwrap().at, first);
        reader.presents = Some((Instant::now(), 0));
        reader.shown = Some(174.0);
        reader.read(false);
        assert_eq!(reader.shown, Some(174.0));
    }

    #[test]
    fn the_ring_keeps_the_newest_when_it_goes_round() {
        let _turn = TURN.lock().unwrap_or_else(|e| e.into_inner());
        let mut now = 9_000_000_000u64;
        note_at(80_001, now);
        for i in 0..RING as u64 + 500 {
            now += 1000 + i % 7;
            note_at(80_001, now);
        }
        let times: Vec<f32> = newest(FIRST.load(Relaxed)).collect();
        assert_eq!(times.len(), RING - 64);
        let last = RING as u64 + 499;
        for (back, ms) in times.iter().enumerate() {
            let i = last - back as u64;
            assert_eq!(*ms, (1000 + i % 7) as f32 / 1000.0);
        }
    }

    #[test]
    fn a_window_of_time_ends_with_the_frame_that_fills_it() {
        assert_eq!(within([400.0f32, 400.0, 400.0, 400.0].into_iter(), 1000.0).len(), 3);
        assert_eq!(within([5.0f32; 10].into_iter(), 1000.0).len(), 10);
        assert!(within(std::iter::empty(), 1000.0).is_empty());
    }

    #[test]
    fn the_minute_needs_a_hundred_frames_and_holds_the_slow_tail() {
        assert_eq!(Minute::of(vec![10.0; 99]), None);
        let mut times = vec![10.0f32; 200];
        times[17] = 90.0;
        let m = Minute::of(times).expect("enough frames");
        // The slowest two of 200: 90 and 10.
        assert_eq!(m.low1, 50.0);
        assert_eq!((m.low01, m.longest), (90.0, 90.0));
        assert_eq!(m.p99, 10.0, "198 of 200 take no longer");
        assert!((m.mean - 10.4).abs() < 1e-3);
    }

    #[test]
    fn what_holds_the_rate_back_follows_the_cards_idle_time() {
        assert_eq!(Bound::of(None, 90.0, &[]), None, "no card clock, no claim");
        assert_eq!(Bound::of(Some(99.0), 0.0, &[]), None);
        assert_eq!(Bound::of(Some(98.0), 60.0, &[]), Some(Bound::Gpu));
        assert_eq!(Bound::of(Some(70.0), 59.9, &[]), Some(Bound::Cap));
        assert_eq!(Bound::of(Some(70.0), 30.1, &[]), Some(Bound::Cap));
        assert_eq!(Bound::of(Some(70.0), 87.0, &[]), Some(Bound::Cpu));
        assert_eq!(Bound::of(Some(70.0), 87.0, &[60.0, 144.0]), Some(Bound::Cpu));
        // A screen's own rate, half of it, and what Reflex leaves below it.
        for at_the_screen in [144.0, 72.0, 138.2] {
            assert_eq!(Bound::of(Some(70.0), at_the_screen, &[144.0]), Some(Bound::Cap), "{at_the_screen}");
        }
    }

    #[test]
    fn the_parts_add_up_to_what_the_system_counts() {
        let mb = 1u64 << 20;
        let held = [(Pool::Textures, 900 * mb), (Pool::Streamed, 3000 * mb), (Pool::Bind, 200 * mb), (Pool::Copies, 10 * mb)];
        let parts = parts(&held, 300 * mb, 5000 * mb);
        assert_eq!(parts.iter().map(|p| p.bytes).sum::<u64>(), 5000 * mb);
        // The order is fixed, whatever is largest; small and uncoloured pools go together.
        assert_eq!(parts[0].bytes, 3000 * mb);
        assert_eq!(parts[1].bytes, 900 * mb);
        assert_eq!(parts[2].bytes, 210 * mb);
        assert_eq!(parts.len(), 5);
        // The pools can hold more than the system counts for a moment: nothing below zero.
        assert!(super::parts(&held, 300 * mb, 100 * mb).iter().all(|p| p.bytes < 4000 * mb));
    }

    #[test]
    fn names_lose_what_every_name_says() {
        assert_eq!(tidy("AMD Ryzen 7 7800X3D 8-Core Processor"), "AMD Ryzen 7 7800X3D");
        assert_eq!(tidy("Intel(R) Core(TM) i7-7700K CPU @ 4.20GHz"), "Intel Core i7-7700K");
        assert_eq!(tidy("13th Gen Intel(R) Core(TM) i9-13900K"), "13th Gen Intel Core i9-13900K");
        assert_eq!(tidy("NVIDIA GeForce RTX 3060 Ti"), "NVIDIA GeForce RTX 3060 Ti");
    }

    #[test]
    fn this_pc_tells_its_processor_and_its_load() {
        let (cores, threads) = processor_counts();
        assert!(threads >= 1 && cores >= 1 && cores <= threads, "{cores} cores, {threads} threads");
        let before = Processor::now().expect("the system tells its times");
        std::thread::sleep(std::time::Duration::from_millis(60));
        let [game, system] = Processor::now().and_then(|now| now.since(before)).expect("some time went by");
        assert!((0.0..=100.0).contains(&game) && (0.0..=100.0).contains(&system));
    }
}
