// Streaming and allocation work adapted from fixafail/Razor a64bf95 + a63a53d (GPL-3.0-or-later).
// Adapted from fixafail/Razor 9a53a31, 4684b4b and skuza-oss/vodka (GPL-3.0-or-later). See CREDITS.md.
// Memory management adapted from fixafail/Razor 63abc93 and 20084a9 (GPL-3.0-or-later). See CREDITS.md.
// Concurrency fixes adapted from fixafail/Razor c102dfc and skuza-oss/vodka (GPL-3.0-or-later).
//! The card's memory as one budget for the whole layer: what the system
//! allows, what the layer aims to stay under, and what each pool may be
//! asked to give up for it.
//!
//! The system accounts a budget of the card's own memory to the process and
//! does not refuse what goes past it: it moves the excess to the PC's
//! memory, the card then reads it from there, and frames take seconds until
//! the device is removed (two release runs on a card with a budget of
//! 7.1 GB, as a Series S: 11.8 and 13.6 GB in use at the removal). Nothing
//! of the title's sizes itself by the host's card (its budgets are constants
//! by console), so the bound is the layer's to keep. `crate::hostmem` is
//! the account of what each pool holds; this module is what is done with it.
//!
//! **The figures.** The system's budget and use ([`figures`]) are asked once
//! a frame and held: every reader in a frame goes by the same figures, and
//! a copy made on a title thread costs no call into the system. The launch
//! may name a lower budget (`larp run --card-budget`, [`ask`]): for a
//! card other programs share, and for a run on a large card that is to
//! behave as a small one.
//!
//! **The target** is the budget less a margin ([`Figures::target`]): the
//! system's budget moves by hundreds of MB while a title runs, and what no
//! pool names (the runtime's and the driver's own) grows with it. The layer
//! aims to keep the use at or under the target.
//!
//! **The classes.** A pool is of one class ([`Class`]), which says what is
//! done with it when the use nears the target, in this order:
//! - a cache is dropped (the kept mip textures, `crate::mips` `Store::trim`;
//!   free space of the layer's heaps);
//! - what can be placed in the PC's memory instead is placed there
//!   ([`may_place`], asked when a copy is made);
//! - the title's own demand is left to the title, which bounds it by its
//!   stream budget: that budget stepped down while the world ran had the
//!   title retry refused loads tens of thousands of times a frame and shed
//!   slowly, so nothing here moves it; the player can ask for coarser
//!   streamed textures (the texture detail, [`ask_texture_drop`]), and the
//!   streaming pressure ([`Pressure`]) thins far textures first while the
//!   pool refuses or the card is past its target, which the title then
//!   streams by its own level choice;
//! - the rest is required and is never refused.
//!
//! What was given up is counted in every build and said with the account's
//! line ([`line`]).

use std::sync::Mutex;
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};
use std::time::{Duration, Instant};

use crate::hostmem::Pool;

/// What may be done with a pool's memory when the use nears the target
/// (module comment), in the order it is done.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(usize)]
pub(crate) enum Class {
    /// Held to save work, made again from what the title or the layer still
    /// has: dropped first.
    Cache = 0,
    /// On the card for speed, with a variant in the PC's memory.
    Placeable,
    /// What the title streams, bounded by its own stream budget.
    TitleDemand,
    /// What the title's frame cannot do without.
    Required,
}

/// Every class, in [`Class`]'s order, with its name in the line.
pub(crate) const CLASSES: [(Class, &str); 4] = [
    (Class::Cache, "cache"),
    (Class::Placeable, "placeable"),
    (Class::TitleDemand, "the title's streaming"),
    (Class::Required, "required"),
];

/// The class of `pool`'s memory on the card. The streamed textures are two
/// classes in one pool: the kept ones are a cache, counted apart by the
/// caller (`crate::mips::kept_bytes`).
pub(crate) fn class(pool: Pool) -> Class {
    match pool {
        Pool::Streamed | Pool::Geometry => Class::TitleDemand,
        Pool::Copies | Pool::Bind => Class::Placeable,
        Pool::Textures
        | Pool::FedHeap
        | Pool::RayTracing
        | Pool::FrameGen
        | Pool::Sharpen
        | Pool::Upload
        | Pool::ReadBack
        | Pool::Diagnostics
        | Pool::AliasPool
        | Pool::RayReconstruction => Class::Required,
    }
}

/// The budget the launch asked for, in bytes; 0: the system's.
static ASKED: AtomicU64 = AtomicU64::new(0);

/// The launch names a budget of the card's memory (`larp run
/// --card-budget`), in bytes: it takes the place of the system's where it
/// is lower. Call before the title runs.
pub fn ask(budget: Option<u64>) {
    ASKED.store(budget.unwrap_or(0), Relaxed);
    if let Some(b) = budget {
        tracing::info!("card memory: budget {} MB (--card-budget); the lower of it and the system's holds", b >> 20);
    }
}

/// The card's memory as the layer goes by it, in bytes.
#[derive(Debug, Clone, Copy)]
pub(crate) struct Figures {
    /// The budget: the system's, or the launch's where that is lower.
    pub(crate) budget: u64,
    /// The system's own budget.
    pub(crate) system: u64,
    /// The card's own memory in use, by the system's count.
    pub(crate) used: u64,
}

impl Figures {
    /// What the layer aims to stay under: the budget less a thirty-second
    /// of it, at least [`MARGIN_LEAST`].
    pub(crate) fn target(&self) -> u64 {
        self.budget.saturating_sub((self.budget / 32).max(MARGIN_LEAST))
    }

    /// True when current VRAM usage exceeds the effective budget
    /// (zero budget means unknown and never triggers).
    pub(crate) fn over_budget(&self) -> bool {
        self.budget != 0 && self.used > self.budget
    }

    /// The free space the streamed textures' heaps are held at while the
    /// use is near the target (`crate::mips` `Store::trim`): what the
    /// textures of the next frames take with no heap made. A sixteenth of
    /// the budget, between [`RESERVE_LEAST`] and [`RESERVE_MOST`].
    pub(crate) fn reserve(&self) -> u64 {
        (self.budget / 16).clamp(RESERVE_LEAST, RESERVE_MOST)
    }
}

/// The least margin between the budget and the target. (A sixteenth of the
/// budget, at least 256 MB, held a 6 GB card at 4.7-4.8 GB of a budget of
/// 5226 MB that never moved, with streamed textures thinned for want of
/// room.)
const MARGIN_LEAST: u64 = 160 << 20;
/// The bounds of [`Figures::reserve`].
const RESERVE_LEAST: u64 = 256 << 20;
const RESERVE_MOST: u64 = 1 << 30;

/// How long figures are held when no frame begins (a load).
const HELD: Duration = Duration::from_millis(50);

/// The last look at the system: the frame and the time of it, what it
/// gave, and the bytes of the streamed textures' heaps then.
struct Look {
    frame: u64,
    at: Option<Instant>,
    figures: Option<Figures>,
    heaps: u64,
    /// Bytes reserved via [`may_place`] since the last `video_memory()` refresh,
    /// kept under [`LOOK`] so check-and-reserve is strictly atomic (`RZ-SAF-06`/`K19`).
    placed_since: u64,
    epoch: u64,
}

static LOOK: Mutex<Look> = Mutex::new(Look {
    frame: 0,
    at: None,
    figures: None,
    heaps: 0,
    placed_since: 0,
    epoch: 0,
});

fn refresh_look_locked(l: &mut Look, host: &crate::host::Host, frame: u64) {
    if l.at.is_some_and(|at| l.frame == frame && at.elapsed() < HELD) {
        return;
    }
    let asked = ASKED.load(Relaxed);
    l.figures = host.video_memory().map(|[system, used, ..]| Figures {
        budget: if asked == 0 { system } else { system.min(asked) },
        system,
        used,
    });
    l.heaps = crate::texheap::bytes().map_or(0, |[heaps, _]| heaps);
    l.placed_since = 0;
    l.epoch = l.epoch.wrapping_add(1);
    (l.frame, l.at) = (frame, Some(Instant::now()));
    add(LOOKS, 1);
    if l.figures.is_some_and(|f| f.used > f.target()) {
        add(LOOKS_OVER, 1);
    }
}

/// First call per frame (or after HELD while loading). Do not initialize
/// a host just for telemetry.
fn look() -> (Option<Figures>, u64) {
    // Before the look is kept: a later caller with a host gets its own.
    let Some(host) = crate::host::host_if_initialized() else {
        return (None, 0);
    };
    let mut l = LOOK.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
    refresh_look_locked(&mut l, host, crate::frame::current());
    (l.figures, l.heaps)
}

/// The card's memory as the layer goes by it this frame; `None`: the
/// system reports no figures.
pub(crate) fn figures() -> Option<Figures> {
    look().0
}

/// Last available sample for logging. Calling look here could refresh the
/// budget and reset the allocation counters just to produce a report.
pub(crate) fn last_figures() -> Option<Figures> {
    LOOK.try_lock().ok()?.figures
}

/// The texture detail the player asked for (`larp_game` `settings.rs`
/// `Target::TextureDetail`): how many levels below the title's choice every
/// streamed texture is asked for, 0 to 2. The title's own band choice is
/// replaced whole by one that takes this many bands off its answer
/// (`apps/larp` `hooks.rs` `stream_band`); the title then drops the
/// levels through its own jobs and sets its own views. Textures loaded
/// whole with their resource have no bands and keep every level.
static TEXTURE_DROP: AtomicU64 = AtomicU64::new(0);

/// Whether the title's band choice is the layer's (`stream_band` placed).
static TEXTURE_DROP_PLACED: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

/// The player's texture detail: `levels` below the title's choice.
pub fn ask_texture_drop(levels: u32) {
    let levels = levels.min(MOST_TEXTURE_DROP);
    if TEXTURE_DROP.swap(u64::from(levels), Relaxed) != u64::from(levels) {
        tracing::info!("card memory: streamed textures {levels} levels below the title's choice");
    }
}

/// Optional Low-VRAM maximum dimension cap for streamed BCn 2D textures
/// (`LARP_MAX_TEXTURE_DIM=1024|512`, `0` = off / 100% bit-exact default).
/// Implemented as zero-cost mip-skip in `crate::mips` (never CPU/GPU downscaling)
/// and strictly restricted to mipmapped block-compressed 2D world textures so
/// UI, render targets, depth/shadow maps, LUTs, and CPU-read textures are never
/// altered.
static MAX_TEXTURE_DIM: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(u32::MAX);

fn parse_max_texture_dim(value: Option<&str>) -> u32 {
    let Some(raw) = value.map(str::trim).filter(|s| !s.is_empty()) else {
        return 0;
    };
    let lower = raw.to_ascii_lowercase();
    if matches!(lower.as_str(), "0" | "off" | "none" | "false" | "full" | "unlimited") {
        return 0;
    }
    match lower.parse::<u32>() {
        Ok(v) if v >= 256 => v.min(4096),
        _ => 0,
    }
}

/// Sets the Low-VRAM maximum streamed texture dimension (`0` disables).
pub fn ask_max_texture_dim(dim: u32) {
    let clamped = if dim == 0 { 0 } else { dim.clamp(256, 4096) };
    let prev = MAX_TEXTURE_DIM.swap(clamped, Relaxed);
    if clamped != 0 && prev != clamped {
        tracing::info!(
            max_dim = clamped,
            "card memory: Low-VRAM mip-skip active — BCn 2D streamed textures capped to <= {clamped} px (LARP_MAX_TEXTURE_DIM)"
        );
    }
}

/// Returns the active Low-VRAM maximum streamed texture dimension (`0` = off).
pub fn max_texture_dim() -> u32 {
    let cur = MAX_TEXTURE_DIM.load(Relaxed);
    if cur != u32::MAX {
        return cur;
    }
    let parsed = parse_max_texture_dim(std::env::var("LARP_MAX_TEXTURE_DIM").ok().as_deref());
    let _ = MAX_TEXTURE_DIM.compare_exchange(u32::MAX, parsed, Relaxed, Relaxed);
    let active = MAX_TEXTURE_DIM.load(Relaxed);
    if active != 0 {
        static SAID: std::sync::Once = std::sync::Once::new();
        SAID.call_once(|| {
            tracing::info!(
                max_dim = active,
                "card memory: Low-VRAM mip-skip active — BCn 2D streamed textures capped to <= {active} px (LARP_MAX_TEXTURE_DIM)"
            );
        });
    }
    active
}

/// The most levels [`ask_texture_drop`] takes: the bands are four, and the
/// coarsest stays.
const MOST_TEXTURE_DROP: u32 = 2;

/// The levels below the title's choice; read at every band the title
/// chooses.
pub fn texture_drop() -> u32 {
    TEXTURE_DROP.load(Relaxed) as u32
}

/// The levels below the title's choice for a texture the title put in
/// `band` (0 the coarsest, 3 the finest and nearest): the player's texture
/// detail, or the streaming pressure's where that asks for more
/// ([`Pressure`]). Called at every band the title chooses; the pressure is
/// stepped by the frame ([`pressure_tick`]), not here: the title chooses
/// bands only when it looks at a texture again, which may be seldom.
pub fn band_drop(band: u32) -> u32 {
    BAND_CALLS.fetch_add(1, Relaxed);
    effective_drop(texture_drop(), band, PRESSURE_LEVEL.load(Relaxed) as u32, PROTECT_SMALL.load(Relaxed))
}

// Legend[FAC] (FiXaFAiL): pressure remains observable on all adapters. Only the
// small-card policy can alter the title's choice without an explicit user drop.
static PROTECT_SMALL: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

pub(crate) fn protect_small_card(enabled: bool) {
    PROTECT_SMALL.store(enabled, Relaxed);
}

fn effective_drop(manual: u32, band: u32, pressure: u32, protect: bool) -> u32 {
    if protect { manual.max(adaptive_drop(pressure, band)) } else { manual }
}

/// Bands chosen since the start, for the pressure's periodic line.
static BAND_CALLS: AtomicU64 = AtomicU64::new(0);

/// The levels the streaming pressure `level` takes off a texture in `band`:
/// the farthest bands first, the nearest last, so what is in front of the
/// camera keeps its detail longest.
///
/// | level | bands 0-1 (far) | band 2 | band 3 (near) |
/// |-------|-----------------|--------|---------------|
/// | 0     | 0               | 0      | 0             |
/// | 1     | 1               | 0      | 0             |
/// | 2     | 1               | 1      | 0             |
/// | 3     | 2               | 1      | 1             |
/// | 4     | 2               | 2      | 2             |
pub(crate) fn adaptive_drop(level: u32, band: u32) -> u32 {
    let far = band <= 1;
    match level {
        0 => 0,
        1 => u32::from(far),
        2 => u32::from(band <= 2),
        3 => 1 + u32::from(far),
        _ => MOST_TEXTURE_DROP,
    }
}

/// The streaming pressure: how far the streamed textures are thinned below
/// the title's choice, by distance ([`adaptive_drop`]), so the title's
/// streamed pool and the card hold what is near and needed now.
///
/// The title's streaming is sized for a console's memory. On a small card
/// its pool fills, and the title then retries the loads refused at the
/// pool's budget without end: tens of millions of refusals a minute, each
/// under its pager's lock, the CPU spent on them and the refused models
/// (roads, faces) and their lighting left out (#3080). Thinning far textures
/// gives that room back to what is near, which the title then streams by its
/// own jobs; its own priorities and prefetch by motion stay its own.
///
/// Stepped once a frame: up one level after [`RAISE_FRAMES`] frames in a row
/// with refusals at the pool's budget or the card's use past its target;
/// down one after a calm of [`LOWER_FRAMES`] frames (no refusals, the pool
/// under nine tenths of its budget, the card under its target), the calm
/// asked for doubling each time a lowering is undone soon after
/// ([`BOUNCE_FRAMES`]), up to [`MOST_BOUNCES`] doublings. Above the last
/// level that preserves near detail, a healthy card and arena can also
/// start that calm when only the automatic pool limit is binding.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) struct Pressure {
    pub(crate) level: u32,
    /// Frames in a row under pressure, and calm.
    hot: u32,
    calm: u32,
    /// Lowerings undone soon after, which lengthen the calm asked for.
    bounces: u32,
    /// Frames since the last lowering (saturating).
    since_lower: u32,
}

/// One frame's figures for [`Pressure::step`].
#[derive(Debug, Clone, Copy)]
pub(crate) struct Sample {
    /// Hand-outs refused at the pool's budget or for room since the last step.
    pub(crate) refused: u64,
    /// The pool's use in thousandths of its budget.
    pub(crate) pool_milli: u64,
    /// The card's use is past the layer's target.
    pub(crate) card_over: bool,
    /// Only the automatic pool limit can be binding, with room on the card.
    pub(crate) protect_near: bool,
}

// Match the point at which the streamed texture heaps need no trimming
// (mips::Store::trim). Unknown headroom and arena exhaustion fail closed.
fn protect_near(automatic: bool, room_refusals: u64, card: Option<Figures>) -> bool {
    automatic
        && room_refusals == 0
        && card.is_some_and(|f| f.used.saturating_add(f.reserve()) <= f.target())
}

pub(crate) const MOST_PRESSURE: u32 = 4;
/// The most the card past its target raises the pressure to (far and middle
/// bands thinned, the nearest whole).
const CARD_OVER_MOST: u32 = 2;
const RAISE_FRAMES: u32 = 8;
const LOWER_FRAMES: u32 = 450;
const BOUNCE_FRAMES: u32 = 300;
const MOST_BOUNCES: u32 = 3;

impl Default for Pressure {
    fn default() -> Self {
        Self::NEW
    }
}

impl Pressure {
    /// At level 0, with no lowering behind it.
    const NEW: Pressure = Pressure { level: 0, hot: 0, calm: 0, bounces: 0, since_lower: u32::MAX };

    /// Steps by one frame's figures; the new level if it changed.
    pub(crate) fn step(&mut self, s: Sample) -> Option<u32> {
        self.since_lower = self.since_lower.saturating_add(1);
        // The card past its target raises only to CARD_OVER_MOST and holds
        // there: much of its use is no streamed texture's (the runtime's,
        // the title's targets and geometry), and thinning the near ones for
        // it would leave them blurred for good. A small automatic pool
        // alone can reject retries every frame even with ample card memory.
        let card_pressed = s.card_over && self.level < CARD_OVER_MOST;
        let can_thin = self.level < CARD_OVER_MOST || !s.protect_near;
        if card_pressed || (s.refused > 0 && can_thin) {
            self.calm = 0;
            self.hot += 1;
            if self.hot >= RAISE_FRAMES && self.level < MOST_PRESSURE {
                self.hot = 0;
                if self.since_lower <= BOUNCE_FRAMES {
                    self.bounces = (self.bounces + 1).min(MOST_BOUNCES);
                }
                self.level += 1;
                return Some(self.level);
            }
            return None;
        }
        self.hot = 0;
        // Once the reserve is back, restore near detail at the usual
        // debounced rate even if retries keep the automatic pool full.
        let recovering_near = s.protect_near && self.level > CARD_OVER_MOST;
        let hold_card = s.card_over && self.level <= CARD_OVER_MOST;
        if !recovering_near && (s.refused > 0 || s.pool_milli >= 900 || hold_card) {
            self.calm = 0;
            return None;
        }
        self.calm += 1;
        if self.level > 0 && self.calm >= LOWER_FRAMES << self.bounces {
            self.calm = 0;
            self.level -= 1;
            self.since_lower = 0;
            if self.level == 0 {
                self.bounces = self.bounces.saturating_sub(1);
            }
            return Some(self.level);
        }
        None
    }
}

/// [`Pressure::level`], read at every band.
static PRESSURE_LEVEL: AtomicU64 = AtomicU64::new(0);
/// The frame the pressure was last stepped in.
static PRESSURE_FRAME: AtomicU64 = AtomicU64::new(u64::MAX);
static PRESSURE: Mutex<Pressure> = Mutex::new(Pressure::NEW);

/// Steps the pressure once for the title's frame `frame`; called as the
/// frame begins (`crate::frame`). A second call for the same frame does
/// nothing.
pub(crate) fn pressure_tick(frame: u64) {
    let last = PRESSURE_FRAME.load(Relaxed);
    if last == frame || PRESSURE_FRAME.compare_exchange(last, frame, Relaxed, Relaxed).is_err() {
        return;
    }
    let Ok(mut p) = PRESSURE.try_lock() else { return };
    let Some(pool) = crate::pager::pressure_sample() else { return };
    let (used, budget, room_refusals) = (pool.used, pool.budget, pool.room_refusals);
    let refused = pool.budget_refusals.saturating_add(room_refusals);
    let card = figures();
    let card_over = card.is_some_and(|f| f.used > f.target());
    let protect_near = protect_near(pool.automatic, room_refusals, card);
    let pool_milli = if budget == 0 { 0 } else { (u128::from(used) * 1000 / u128::from(budget)) as u64 };
    if frame % 600 == 0 {
        tracing::debug!(
            level = p.level,
            pool_mb = used >> 20,
            budget_mb = budget >> 20,
            refused,
            room_refusals,
            card_over,
            protect_near,
            bands = BAND_CALLS.load(Relaxed),
            "streaming pressure"
        );
    }
    if let Some(level) = p.step(Sample { refused, pool_milli, card_over, protect_near }) {
        PRESSURE_LEVEL.store(u64::from(level), Relaxed);
        tracing::info!(
            level,
            pool_mb = used >> 20,
            budget_mb = budget >> 20,
            refused,
            room_refusals,
            card_over,
            protect_near,
            // Legend[FAC] (FiXaFAiL): pressure alone is not evidence of an actual mip drop.
            adaptive_mips = PROTECT_SMALL.load(Relaxed),
            manual_drop = texture_drop(),
            "streaming pressure: level {level} of {MOST_PRESSURE}"
        );
    }
}

/// The streaming pressure's level now, for the menu and the panel.
pub fn pressure_level() -> u32 {
    PRESSURE_LEVEL.load(Relaxed) as u32
}

/// The title's band choice is the layer's: [`ask_texture_drop`] reaches it.
pub fn texture_drop_placed() {
    TEXTURE_DROP_PLACED.store(true, Relaxed);
}

/// The texture detail's line for the menu: empty when it takes effect.
pub fn texture_drop_status() -> String {
    if TEXTURE_DROP_PLACED.load(Relaxed) {
        String::new()
    } else {
        larp_core::i18n::text("status.texture_drop_inactive").to_owned()
    }
}

/// Whether the streamed textures' heaps may grow by `bytes`: the use, with
/// what those heaps grew by since the frame's look, stays at or under the
/// target. With no figures, they may.
pub(crate) fn may_grow(bytes: u64) -> bool {
    let (Some(f), at_look) = look() else { return true };
    let grown = crate::texheap::bytes().map_or(0, |[heaps, _]| heaps.saturating_sub(at_look));
    f.used + grown + bytes <= f.target()
}

/// Headroom reserved out of the 80% placeable limit on `<10 GiB` cards when
/// frame generation is requested so Streamline / DLSS-FG / FSR-FG optical-flow
/// and history buffers do not collide with placeable shadow/window buffers
/// (`RZ-SAF-06`).
const UPSCALER_ROOM: u64 = 512 << 20;

fn upscaler_room_for(physical: u64, fg_asked: bool) -> u64 {
    if fg_asked && physical > 0 && physical < (10 << 30) {
        UPSCALER_ROOM
    } else {
        0
    }
}

/// An epoch-scoped reservation from [`may_place`].
///
/// Call [`PlacedReservation::commit`] once the host allocation succeeds.
/// Dropping without committing rolls back `bytes` from [`LOOK`] **only** if
/// `LOOK` is still in the exact refresh epoch that recorded the reservation
/// (never erasing a newer epoch's live reservations, and no-op when `figures`
/// or `host` was unavailable).
#[must_use = "commit a PlacedReservation after allocation succeeds, or drop to roll back"]
pub(crate) struct PlacedReservation {
    bytes: u64,
    epoch: Option<u64>,
}

impl PlacedReservation {
    pub(crate) fn commit(mut self) {
        self.epoch = None;
    }
}

impl Drop for PlacedReservation {
    fn drop(&mut self) {
        if let Some(epoch) = self.epoch.take() {
            let mut l = LOOK.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
            release_placed_in(&mut l, self.bytes, epoch);
        }
    }
}

fn reserve_placed_in(l: &mut Look, bytes: u64, reserve: u64) -> Option<Option<u64>> {
    let Some(f) = l.figures else { return Some(None) };
    let limit = (f.budget / 10 * 8).saturating_sub(reserve);
    let next = f.used.saturating_add(l.placed_since).saturating_add(bytes);
    if next <= limit {
        l.placed_since = l.placed_since.saturating_add(bytes);
        Some(Some(l.epoch))
    } else {
        None
    }
}

fn release_placed_in(l: &mut Look, bytes: u64, epoch: u64) {
    if l.epoch == epoch {
        l.placed_since = l.placed_since.saturating_sub(bytes);
    }
}

/// Whether a copy of title memory of `bytes` may be made in the card's
/// memory instead of the PC's (`crate::shadow`): with it the use stays
/// under four fifths of the budget (less [`UPSCALER_ROOM`] on `<10 GiB` cards
/// when frame generation is requested). Copies are made as the world loads,
/// before its textures and targets are on the card: the fifth is theirs.
/// With no figures, it may. What was allowed since the frame's look is
/// reserved atomically under [`LOOK`] so concurrent callers cannot overshoot,
/// and rolled back automatically if the returned [`PlacedReservation`] is
/// dropped without [`PlacedReservation::commit`].
pub(crate) fn may_place(bytes: u64) -> Option<PlacedReservation> {
    let Some(host) = crate::host::host_if_initialized() else {
        return Some(PlacedReservation { bytes: 0, epoch: None });
    };
    let frame = crate::frame::current();
    let reserve = upscaler_room_for(host.adapter_memory(), crate::dlssfg::is_asked());
    let mut l = LOOK.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
    refresh_look_locked(&mut l, host, frame);
    let epoch = reserve_placed_in(&mut l, bytes, reserve)?;
    Some(PlacedReservation { bytes, epoch })
}

/// Whether the host copies of the title's alias pool share memory as the
/// title's resources share pages (`crate::poolheap`): on a card whose
/// budget is under [`SHARE_UNDER`]. Sharing saves memory and nothing else,
/// so a card with room keeps a host copy of its own for each resource.
/// `LARP_ALIAS_SHARE=1` or `0` (also `true`/`on`/`yes` or `false`/`off`/`no`)
/// says it for the run, whatever the card.
pub(crate) fn share_pool() -> bool {
    static ASKED: std::sync::LazyLock<Option<bool>> =
        std::sync::LazyLock::new(|| parse_alias_share_override(std::env::var_os("LARP_ALIAS_SHARE").as_deref()));
    // By the first figures there are, and then for the run: the budget
    // moves while the title runs, and a pool laid out is not taken apart.
    static BY_BUDGET: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    ASKED.unwrap_or_else(|| match BY_BUDGET.get() {
        Some(&share) => share,
        None => figures().is_some_and(|f| *BY_BUDGET.get_or_init(|| shares_under(f.budget))),
    })
}

/// Whether the small host copies are packed into heaps they share
/// (`crate::copyheaps`): on an AMD card whose budget is under
/// [`SHARE_UNDER`], on Windows ([`packs_on`]), where a committed buffer of
/// 64 KiB takes 256 KiB. Packing saves memory and nothing else, so other
/// cards make each copy committed. `LARP_PACK_COPIES=1` or `0` says it for
/// the run, whatever the card.
pub(crate) fn pack_copies() -> bool {
    static ASKED: std::sync::LazyLock<Option<bool>> =
        std::sync::LazyLock::new(|| match std::env::var("LARP_PACK_COPIES").as_deref() {
            Ok("1") => Some(true),
            Ok("0") => Some(false),
            _ => None,
        });
    // By the first figures there are, and then for the run, as
    // [`share_pool`].
    static BY_CARD: std::sync::OnceLock<bool> = std::sync::OnceLock::new();
    ASKED.unwrap_or_else(|| match BY_CARD.get() {
        Some(&pack) => pack,
        None => figures().is_some_and(|f| {
            *BY_CARD.get_or_init(|| {
                packs_on(crate::host::host().is_some_and(|h| h.is_amd()), crate::host::on_wine(), f.budget)
            })
        }),
    })
}

fn shares_under(budget: u64) -> bool {
    budget < SHARE_UNDER
}

/// [`pack_copies`]' rule by the card: an AMD card's, with a budget under
/// [`SHARE_UNDER`], on Windows' own driver. Under Wine the calls go to
/// vkd3d-proton, whose small committed buffers were not measured, so there
/// each copy stays committed (`LARP_PACK_COPIES=1` still packs them).
fn packs_on(amd: bool, wine: bool, budget: u64) -> bool {
    amd && !wine && shares_under(budget)
}

/// Parses `LARP_ALIAS_SHARE` using the shared switch words (case-insensitive,
/// surrounding whitespace ignored). Blank or unrecognised values return `None`
/// so the automatic `< 12 GiB` budget rule applies.
fn parse_alias_share_override(value: Option<&std::ffi::OsStr>) -> Option<bool> {
    match larp_core::switch::word_in("LARP_ALIAS_SHARE", value, &["1", "true", "on", "yes", "0", "false", "off", "no"]) {
        Some("1" | "true" | "on" | "yes") => Some(true),
        Some("0" | "false" | "off" | "no") => Some(false),
        _ => None,
    }
}

/// Process and system RAM/commit telemetry (MiB) sampled only on the 30-second
/// periodic memory summary. Missing OS queries return `None` rather than 0 so
/// unsupported queries never masquerade as zero headroom.
// Adapted from readmet3xt-lab/Beer-by-Foxhound 8605958 (GPL-3.0-or-later).
#[cfg(windows)]
pub(crate) fn host_memory_mb() -> [Option<u64>; 4] {
    use windows_sys::Win32::System::ProcessStatus::{K32GetProcessMemoryInfo, PROCESS_MEMORY_COUNTERS};
    use windows_sys::Win32::System::SystemInformation::{GlobalMemoryStatusEx, MEMORYSTATUSEX};
    use windows_sys::Win32::System::Threading::GetCurrentProcess;

    let mut process = PROCESS_MEMORY_COUNTERS {
        cb: size_of::<PROCESS_MEMORY_COUNTERS>() as u32,
        ..Default::default()
    };
    let mut system = MEMORYSTATUSEX {
        dwLength: size_of::<MEMORYSTATUSEX>() as u32,
        ..Default::default()
    };
    // SAFETY: current process handle and two writable output structs with declared sizes.
    let process_ok = unsafe { K32GetProcessMemoryInfo(GetCurrentProcess(), &mut process, process.cb) } != 0;
    // SAFETY: dwLength matches MEMORYSTATUSEX.
    let system_ok = unsafe { GlobalMemoryStatusEx(&mut system) } != 0;
    [
        process_ok.then_some(process.WorkingSetSize as u64 >> 20),
        process_ok.then_some(process.PagefileUsage as u64 >> 20),
        system_ok.then_some(system.ullAvailPhys >> 20),
        system_ok.then_some(system.ullAvailPageFile >> 20),
    ]
}

#[cfg(not(windows))]
pub(crate) fn host_memory_mb() -> [Option<u64>; 4] {
    [None; 4]
}

/// The memory as it stood at a fatal GPU error, for the log: most of them are reported without a
/// word on it, and the frame lines before are seconds old.
struct FailureNote {
    card: Option<Figures>,
    pressure: u32,
    /// [`crate::pager::refusal_totals`].
    refused: (u64, u64, u64),
    /// [`host_memory_mb`].
    host: [Option<u64>; 4],
    /// [`crate::rt::failure_totals`].
    structures: (u64, u64),
}

impl std::fmt::Display for FailureNote {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match &self.card {
            Some(c) => write!(
                f,
                "card memory {} of {} MB at the last look (the system's budget {} MB)",
                c.used >> 20,
                c.budget >> 20,
                c.system >> 20
            )?,
            None => write!(f, "card memory not known")?,
        }
        let mb = |v: Option<u64>| v.map_or_else(|| "unknown".to_owned(), |v| format!("{v} MB"));
        write!(
            f,
            ", streaming pressure level {}, streamed hand-outs refused since the start: {} for the title's \
             budget, {} for room, {} for a mapping; process working set {}, commit {}; free RAM {}, commit {}; ray-tracing structures since the start: \
             {} refused as larger than their place, {} built on the layer's scratch for want of the title's",
            self.pressure,
            self.refused.0,
            self.refused.1,
            self.refused.2,
            mb(self.host[0]),
            mb(self.host[1]),
            mb(self.host[2]),
            mb(self.host[3]),
            self.structures.0,
            self.structures.1,
        )
    }
}

/// The memory now, in a line for the log of a fatal GPU error. Waits for no lock (another thread may
/// hold it for good by now): what cannot be read is said as not known.
pub(crate) fn failure_note() -> String {
    FailureNote {
        card: last_figures(),
        pressure: pressure_level(),
        refused: crate::pager::refusal_totals(),
        host: host_memory_mb(),
        structures: crate::rt::failure_totals(),
    }
    .to_string()
}

#[cfg(test)]
mod failure_note_tests {
    use super::{Figures, FailureNote, LOOK, failure_note};

    #[test]
    fn the_note_says_each_figure_and_what_is_not_known() {
        let note = FailureNote {
            card: Some(Figures { budget: 7000 << 20, system: 7200 << 20, used: 7100 << 20 }),
            pressure: 2,
            refused: (12, 3, 1),
            host: [Some(9012), Some(14523), Some(2210), Some(5120)],
            structures: (1, 4),
        };
        assert_eq!(
            note.to_string(),
            "card memory 7100 of 7000 MB at the last look (the system's budget 7200 MB), streaming pressure level 2, \
             streamed hand-outs refused since the start: 12 for the title's budget, 3 for room, 1 for a mapping; \
             process working set 9012 MB, commit 14523 MB; free RAM 2210 MB, commit 5120 MB; ray-tracing structures since the start: 1 refused as \
             larger than their place, 4 built on the layer's scratch for want of the title's"
        );
        let unknown = FailureNote { card: None, host: [None; 4], ..note }.to_string();
        assert!(unknown.starts_with("card memory not known, ") && unknown.contains("free RAM unknown, commit unknown;"));
        assert!(!unknown.contains('\n'));
    }

    /// A thread that died or hangs with the figures in hand does not keep the note from the log.
    #[test]
    fn the_note_does_not_wait_for_the_figures() {
        let held = LOOK.lock().unwrap_or_else(|e| e.into_inner());
        let note = std::thread::spawn(failure_note);
        let deadline = std::time::Instant::now() + std::time::Duration::from_secs(20);
        while !note.is_finished() {
            assert!(std::time::Instant::now() < deadline, "the note waits for the lock");
            std::thread::sleep(std::time::Duration::from_millis(1));
        }
        drop(held);
        assert!(note.join().unwrap().starts_with("card memory not known, "));
    }
}

/// The budget under which the alias pool's host copies share memory
/// ([`share_pool`]) and AMD Windows small copies pack ([`packs_on`]): as a
/// Series S, with a host copy each, the layer held 9.4 to 9.7 GB on the card.
/// A 12 GB card's DXGI process budget is typically 10.5 to 11.2 GiB, while a
/// 16 GB card reports ~14.5 to 15.2 GiB, so 12 GiB covers 8–12 GB cards
/// without affecting 16+ GB cards.
pub(crate) const SHARE_UNDER: u64 = 12 << 30;

// What was given up and what went past the target, since the last line.
const LOOKS: usize = 0;
const LOOKS_OVER: usize = 1;
/// Kept textures dropped for the target, and their bytes.
pub(crate) const KEPT_DROPPED: usize = 2;
pub(crate) const KEPT_DROPPED_BYTES: usize = 3;
/// Textures placed in a heap made past the target (no room in the heaps
/// there were), and textures larger than a heap, given one of their own.
pub(crate) const PAST_TARGET: usize = 4;
pub(crate) const OWN_HEAP: usize = 5;
/// Streamed textures placed; those of them placed on 4 KiB, and the bytes
/// that took less than the default alignment would have
/// (`crate::texheap`).
pub(crate) const PLACED: usize = 6;
pub(crate) const PLACED_SMALL: usize = 7;
pub(crate) const PLACED_SMALL_SAVED: usize = 8;
const COUNTS: usize = 9;

static COUNT: [AtomicU64; COUNTS] = [const { AtomicU64::new(0) }; COUNTS];

/// Counts `n` of `what` (one of the constants above).
pub(crate) fn add(what: usize, n: u64) {
    COUNT[what].fetch_add(n, Relaxed);
}

/// The budget's part of the account's line (`crate::hostmem` `line`), with
/// `kept` bytes of kept textures and the account `a`; the counts are since
/// the last call.
pub(crate) fn line(a: &crate::hostmem::Account, kept: u64) -> String {
    let c: [u64; COUNTS] = std::array::from_fn(|i| COUNT[i].swap(0, Relaxed));
    let mb = |b: u64| b >> 20;
    let Some(f) = figures() else {
        return "; the card's budget: the system reports no figures, so nothing is bounded".to_owned();
    };
    let mut by = [0u64; CLASSES.len()];
    for (pool, bytes) in a.largest(crate::hostmem::Place::Card) {
        by[class(pool) as usize] += bytes;
    }
    // The kept textures are the streamed pool's cache; the heaps' free
    // space is nobody's.
    let kept = kept.min(by[Class::TitleDemand as usize]);
    by[Class::TitleDemand as usize] -= kept;
    by[Class::Cache as usize] += kept + a.free[crate::hostmem::Place::Card as usize];
    let named: u64 = by.iter().sum();
    by[Class::Required as usize] += f.used.saturating_sub(named);
    let classes = CLASSES.iter().map(|&(class, name)| format!("{name} {}", mb(by[class as usize]))).collect::<Vec<_>>().join(", ");
    let heaps = crate::texheap::blocks().map_or(String::new(), |[blocks, pooled, all]| {
        format!(
            "; the streamed textures' heaps: {blocks} of {} MB, {} MB in heaps of one texture",
            mb(crate::texheap::block()),
            mb(all.saturating_sub(pooled))
        )
    });
    format!(
        "; the card's budget: target {} of a budget of {}{}, the use {} it by {}; by class: {classes} (what no pool names \
         is with the required){heaps}; since the last line: {} of {} looks over the target, {} kept textures dropped for \
         it ({} MB), {} textures placed in a heap made past it, {} given a heap of their own; of {} streamed textures \
         placed {} on 4 KiB, {} MB less than at 64 KiB",
        mb(f.target()),
        mb(f.budget),
        if f.budget < f.system { " (--card-budget)" } else { "" },
        if f.used > f.target() { "over" } else { "under" },
        mb(f.used.abs_diff(f.target())),
        c[LOOKS_OVER],
        c[LOOKS],
        c[KEPT_DROPPED],
        mb(c[KEPT_DROPPED_BYTES]),
        c[PAST_TARGET],
        c[OWN_HEAP],
        c[PLACED],
        c[PLACED_SMALL],
        mb(c[PLACED_SMALL_SAVED]),
    )
}

/// Physical VRAM on the active rendering adapter. Zero means unknown.
/// Checking a preset must never initialize a device.
pub fn adapter_memory_bytes() -> u64 {
    crate::host::host_if_initialized().map_or(0, |h| h.adapter_memory())
}

#[cfg(test)]
mod tests {
    #[test]
    fn full_detail_is_exact_at_every_pressure_unless_protected() {
        for level in 0..=4 {
            for band in 0..=3 {
                for manual in 0..=2 {
                    assert_eq!(super::effective_drop(manual, band, level, false), manual);
                    assert_eq!(super::effective_drop(manual, band, level, true),
                        manual.max(super::adaptive_drop(level, band)));
                }
            }
        }
    }
    #[cfg(windows)]
    #[test]
    fn summary_samples_process_and_system_memory() {
        let [ram, committed, ram_free, commit_free] = host_memory_mb();
        assert!(ram.is_some_and(|mb| mb > 0));
        assert!(committed.is_some());
        assert!(ram_free.is_some());
        assert!(commit_free.is_some());
    }

    use std::ffi::OsStr;

    use super::*;

    #[test]
    fn may_place_reserves_atomically_without_overshooting_budget() {
        let mut l = Look {
            frame: 1,
            at: None,
            figures: Some(Figures {
                budget: 1000,
                system: 1000,
                used: 500,
            }),
            heaps: 0,
            placed_since: 0,
            epoch: 7,
        };
        // Limit is 80% of 1000 = 800 -> 300 bytes of headroom.
        assert_eq!(reserve_placed_in(&mut l, 200, 0), Some(Some(7)));
        assert_eq!(l.placed_since, 200);
        assert_eq!(reserve_placed_in(&mut l, 150, 0), None, "must reject overshoot");
        assert_eq!(l.placed_since, 200);
        assert_eq!(reserve_placed_in(&mut l, 100, 0), Some(Some(7)));
        assert_eq!(l.placed_since, 300);
        assert_eq!(reserve_placed_in(&mut l, 1, 0), None);
        // Same-epoch release rolls back the failed reservation.
        release_placed_in(&mut l, 100, 7);
        assert_eq!(l.placed_since, 200);
        // Advancing to a new epoch (refresh_look_locked) invalidates stale-epoch releases
        // so a slow failed allocation from epoch 7 cannot erase epoch 8's live reservations.
        l.placed_since = 0;
        l.epoch = 8;
        assert_eq!(reserve_placed_in(&mut l, 250, 0), Some(Some(8)));
        release_placed_in(&mut l, 200, 7);
        assert_eq!(l.placed_since, 250, "stale epoch release must not touch epoch 8");
        // With no figures, reservation is allowed without incrementing placed_since (epoch = None).
        l.figures = None;
        assert_eq!(reserve_placed_in(&mut l, 999, 0), Some(None));
        assert_eq!(l.placed_since, 250);
        // With an upscaler reserve of 100, effective limit is 700 -> only 200 bytes headroom.
        l.figures = Some(Figures { budget: 1000, system: 1000, used: 500 });
        l.placed_since = 0;
        assert_eq!(reserve_placed_in(&mut l, 201, 100), None);
        assert_eq!(reserve_placed_in(&mut l, 200, 100), Some(Some(8)));
        assert_eq!(upscaler_room_for(8 << 30, true), UPSCALER_ROOM);
        assert_eq!(upscaler_room_for(8 << 30, false), 0);
        assert_eq!(upscaler_room_for(16 << 30, true), 0);
        assert_eq!(upscaler_room_for(0, true), 0);
    }

    #[test]
    fn reservations_share_one_budget_even_with_parallel_callers() {
        let sample = Mutex::new(Look {
            frame: 1,
            at: None,
            figures: Some(Figures { budget: 1000, system: 1000, used: 500 }),
            heaps: 0,
            placed_since: 0,
            epoch: 0,
        });
        let winners = std::thread::scope(|scope| {
            let callers: Vec<_> = (0..12)
                .map(|_| scope.spawn(|| reserve_placed_in(&mut sample.lock().unwrap(), 60, 0).is_some()))
                .collect();
            callers.into_iter().map(|t| t.join().unwrap()).filter(|&ok| ok).count()
        });
        assert_eq!(winners, 5);
        let mut sample = sample.into_inner().unwrap();
        assert_eq!(sample.placed_since, 300);
        assert!(reserve_placed_in(&mut sample, u64::MAX, 0).is_none());
        assert_eq!(sample.placed_since, 300);
    }

    #[test]
    fn alias_pool_shares_on_8_to_12_gb_budgets_only() {
        let gb = |n: u64| n << 30;
        // 8 GB card (~6.5–7.4 GiB budget) and 12 GB card (~10.5–11.2 GiB budget): shared.
        assert!(shares_under(gb(6) + (512 << 20)));
        assert!(shares_under(gb(11)));
        assert!(shares_under(gb(12) - 1));
        // 12 GiB budget and 16+ GB cards (~14.5+ GiB budget): unshared.
        assert!(!shares_under(gb(12)));
        assert!(!shares_under(gb(14) + (512 << 20)));
        assert!(!shares_under(gb(23)));
    }

    #[test]
    fn copies_are_packed_only_on_an_amd_card_short_of_memory() {
        let gb = |n: u64| n << 30;
        // 8 GB (~6.5–7.4 GiB) and 12 GB (~10.5–11.2 GiB) AMD cards: packed.
        assert!(packs_on(true, false, gb(6) + (512 << 20)));
        assert!(packs_on(true, false, gb(11)));
        assert!(packs_on(true, false, gb(12) - 1));
        // A 16+ GB AMD card, and any other vendor's: as before.
        assert!(!packs_on(true, false, gb(12)));
        assert!(!packs_on(true, false, gb(15)));
        assert!(!packs_on(false, false, gb(6)));
        assert!(!packs_on(false, false, gb(11)));
        assert!(!packs_on(false, false, gb(23)));
    }

    #[test]
    fn copies_are_not_packed_by_default_under_wine() {
        let gb = |n: u64| n << 30;
        // The same 8–12 GB AMD cards under vkd3d-proton: not measured there,
        // so as before.
        assert!(!packs_on(true, true, gb(6) + (512 << 20)));
        assert!(!packs_on(true, true, gb(12) - 1));
        assert!(!packs_on(false, true, gb(6)));
    }

    #[test]
    fn alias_share_override_accepts_switch_words_and_whitespace() {
        for on in ["1", "true", "TRUE", "on", " yes ", " 1 "] {
            assert_eq!(parse_alias_share_override(Some(OsStr::new(on))), Some(true), "{on:?}");
        }
        for off in ["0", "false", "FALSE", "off", " no ", " 0 "] {
            assert_eq!(parse_alias_share_override(Some(OsStr::new(off))), Some(false), "{off:?}");
        }
        for auto in [None, Some(""), Some("   "), Some("auto"), Some("maybe")] {
            assert_eq!(parse_alias_share_override(auto.map(OsStr::new)), None, "{auto:?}");
        }
    }

    const PRESSED: Sample = Sample { refused: 1000, pool_milli: 1000, ..CALM };
    const CALM: Sample =
        Sample { refused: 0, pool_milli: 700, card_over: false, protect_near: false };

    fn run(p: &mut Pressure, s: Sample, frames: u32) -> Vec<u32> {
        (0..frames).filter_map(|_| p.step(s)).collect()
    }

    #[test]
    fn far_bands_are_thinned_first_and_the_nearest_last() {
        for level in 0..=MOST_PRESSURE {
            for band in 0..3 {
                assert!(adaptive_drop(level, band) >= adaptive_drop(level, band + 1), "level {level} band {band}");
            }
            if level < MOST_PRESSURE {
                for band in 0..=3 {
                    assert!(adaptive_drop(level, band) <= adaptive_drop(level + 1, band));
                }
            }
        }
        assert_eq!((0..=3).map(|b| adaptive_drop(0, b)).collect::<Vec<_>>(), [0, 0, 0, 0]);
        assert_eq!((0..=3).map(|b| adaptive_drop(1, b)).collect::<Vec<_>>(), [1, 1, 0, 0]);
        assert_eq!((0..=3).map(|b| adaptive_drop(MOST_PRESSURE, b)).collect::<Vec<_>>(), [2, 2, 2, 2]);
    }

    #[test]
    fn a_card_with_room_is_never_thinned() {
        let mut p = Pressure::default();
        assert!(run(&mut p, CALM, 10_000).is_empty());
        assert!(run(&mut p, Sample { pool_milli: 950, ..CALM }, 10_000).is_empty());
        assert_eq!(p.level, 0);
    }

    #[test]
    fn refusals_raise_fast_and_calm_lowers_slowly() {
        let mut p = Pressure::default();
        assert_eq!(run(&mut p, PRESSED, RAISE_FRAMES * MOST_PRESSURE), [1, 2, 3, 4]);
        // Held at the most.
        assert!(run(&mut p, PRESSED, 1000).is_empty());
        // A full pool that takes what it asks for holds the level.
        assert!(run(&mut p, Sample { pool_milli: 990, ..CALM }, 10_000).is_empty());
        assert_eq!(run(&mut p, CALM, LOWER_FRAMES - 1), Vec::<u32>::new());
        assert_eq!(run(&mut p, CALM, 1), [3]);
        // The card past its target presses as refusals do.
        let mut q = Pressure::default();
        assert_eq!(run(&mut q, Sample { pool_milli: 500, card_over: true, ..CALM }, RAISE_FRAMES), [1]);
    }

    #[test]
    fn only_automatic_limits_with_a_full_card_reserve_can_protect_near_detail() {
        let budget = 7256 << 20;
        let mut f = Figures { budget, system: budget, used: 5087 << 20 };
        assert!(protect_near(true, 0, Some(f)));
        assert!(!protect_near(false, 0, Some(f)));
        assert!(!protect_near(true, 1, Some(f)));
        assert!(!protect_near(true, 0, None));
        f.used = f.target() - f.reserve();
        assert!(protect_near(true, 0, Some(f)));
        f.used += 1;
        assert!(!protect_near(true, 0, Some(f)));
        f.used = u64::MAX;
        assert!(!protect_near(true, 0, Some(f)));
    }

    #[test]
    fn automatic_limit_rechecks_reserve_after_bursts_and_budget_changes() {
        for mib in [5226u64, 7256] {
            let budget = mib << 20;
            let mut card = Figures { budget, system: budget, used: 0 };
            card.used = card.target() - card.reserve();
            let sample = |f: Figures, room| Sample {
                protect_near: protect_near(true, room, Some(f)),
                card_over: f.used > f.target(),
                ..PRESSED
            };
            let mut p = Pressure::default();
            let full = sample(card, 0);
            assert_eq!(run(&mut p, full, 100), [1, 2]);
            // Sparse allocation failures do not build up heat across good frames.
            for _ in 0..20 {
                assert!(run(&mut p, sample(card, 1), RAISE_FRAMES - 1).is_empty());
                assert_eq!(p.step(full), None);
            }
            // DXGI can reduce the process budget even at unchanged usage.
            let tight = sample(Figures { budget: budget / 2, ..card }, 0);
            assert_eq!(run(&mut p, tight, 2 * RAISE_FRAMES), [3, 4]);
            assert!(run(&mut p, full, LOWER_FRAMES - 1).is_empty());
            assert_eq!(p.step(sample(card, 1)), None);
            assert_eq!(run(&mut p, full, 2 * LOWER_FRAMES), [3, 2]);
            assert_eq!(run(&mut p, sample(card, 1), 2 * RAISE_FRAMES), [3, 4]);
        }
    }

    #[test]
    fn automatic_budget_retries_thin_far_bands_without_latching_near_detail_low() {
        let mut p = Pressure::default();
        let retries = Sample { protect_near: true, ..PRESSED };
        assert_eq!(run(&mut p, retries, 10_000), [1, 2]);
        assert_eq!(adaptive_drop(p.level, 3), 0);
        // No accumulated heat from the retries. Real pressure can still
        // reach the highest level, even after a long run at the limit.
        assert!(run(&mut p, PRESSED, RAISE_FRAMES - 1).is_empty());
        assert_eq!(run(&mut p, PRESSED, 1 + RAISE_FRAMES), [3, 4]);
        assert!(run(&mut p, retries, LOWER_FRAMES - 1).is_empty());
        assert_eq!(run(&mut p, retries, 1 + LOWER_FRAMES), [3, 2]);
        assert!(run(&mut p, Sample { pool_milli: 800, ..retries }, 10_000).is_empty());
        assert_eq!(run(&mut p, CALM, 2 * LOWER_FRAMES), [1, 0]);
    }

    #[test]
    fn a_small_cards_target_leaves_a_thirty_second_of_its_budget() {
        let f = |budget: u64| Figures { budget, system: budget, used: 0 };
        // A 6 GB laptop's budget: 5226 MB, the target 163 MB under it.
        assert_eq!(f(5226 << 20).target() >> 20, 5226 - 5226 / 32 - 1);
        // A small budget keeps the least margin.
        assert_eq!(f(4096 << 20).target(), (4096 - 160) << 20);
        // A large one a thirty-second.
        assert_eq!(f(16 << 30).target(), (16 << 30) - (512 << 20));
    }

    #[test]
    fn the_card_past_its_target_thins_far_bands_only_and_holds() {
        const OVER: Sample = Sample { pool_milli: 500, card_over: true, ..CALM };
        let mut p = Pressure::default();
        // Raised to the card's most and held there, however long.
        assert_eq!(run(&mut p, OVER, 100_000), (1..=CARD_OVER_MOST).collect::<Vec<_>>());
        // Refusals raise past it; the card past its target alone then
        // lowers back to its most, not below.
        let hot = Sample { refused: 5, pool_milli: 1000, card_over: true, protect_near: false };
        assert_eq!(run(&mut p, hot, RAISE_FRAMES * 2), [3, 4]);
        let levels = run(&mut p, OVER, 1_000_000);
        assert_eq!(levels.last(), Some(&CARD_OVER_MOST));
        assert!(levels.iter().all(|&l| l >= CARD_OVER_MOST));
    }

    #[test]
    fn a_lowering_undone_soon_after_asks_for_a_longer_calm() {
        let mut p = Pressure::default();
        run(&mut p, PRESSED, RAISE_FRAMES * 2);
        assert_eq!(p.level, 2);
        assert_eq!(run(&mut p, CALM, LOWER_FRAMES), [1]);
        // Pressed again at once: a bounce.
        assert_eq!(run(&mut p, PRESSED, RAISE_FRAMES), [2]);
        assert_eq!(p.bounces, 1);
        assert!(run(&mut p, CALM, LOWER_FRAMES * 2 - 1).is_empty());
        assert_eq!(run(&mut p, CALM, 1), [1]);
        // Bounces are bounded.
        for _ in 0..10 {
            run(&mut p, PRESSED, RAISE_FRAMES);
            run(&mut p, CALM, LOWER_FRAMES << MOST_BOUNCES);
        }
        assert!(p.bounces <= MOST_BOUNCES);
    }

    #[test]
    fn parse_max_texture_dim_handles_off_defaults_and_bounds() {
        assert_eq!(parse_max_texture_dim(None), 0);
        assert_eq!(parse_max_texture_dim(Some("")), 0);
        assert_eq!(parse_max_texture_dim(Some("0")), 0);
        assert_eq!(parse_max_texture_dim(Some("off")), 0);
        assert_eq!(parse_max_texture_dim(Some("full")), 0);
        assert_eq!(parse_max_texture_dim(Some("128")), 0);
        assert_eq!(parse_max_texture_dim(Some("512")), 512);
        assert_eq!(parse_max_texture_dim(Some("1024")), 1024);
        assert_eq!(parse_max_texture_dim(Some("8192")), 4096);
    }

    #[test]
    fn dxgi_overage_alone_cannot_thin_near_detail() {
        let over = Figures { budget: 6000 << 20, system: 6000 << 20, used: 6100 << 20 };
        assert!(over.over_budget());
        assert!(!Figures { budget: 0, ..over }.over_budget());
        let mut p = Pressure::default();
        let oom = Sample { card_over: over.used > over.target(), ..CALM };
        run(&mut p, oom, RAISE_FRAMES * MOST_PRESSURE);
        assert_eq!(adaptive_drop(p.level, 3), 0);
    }
}
