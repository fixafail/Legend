//! GI Ultra's (the title's fourth RT quality tier, "Q3") full-resolution reflections: what the
//! title's own tables and its reflection reset leave broken there, kept safe by `LARP_RT_Q3_NAN_GUARD`
//! (on unless `=0`). Four parts, each acting only at Ultra or only on the state Ultra leaves:
//!
//! 1. The Ultra row of the quality table holds five vectors that are `[1, 1, 1, 1]`, where the
//!    lower rows hold a low and a high end of a range. The reflection constants' fill divides by
//!    `high - low` for three of them (`vrcpps`, no guard): infinity and NaN, which the denoiser
//!    spreads. They are made finite once, before the title runs ([`guard_table`]); the reset copies
//!    them from the row, so its live copies are finite too. Other tiers' rows are not touched.
//! 2. The full-resolution switch (`sr_upscale_mode`, 0 = the title's direct path, 1 = its
//!    half-resolution 2x upscaler) is written by the timecycle tick, every tick, from a timecycle
//!    value, whatever the tier: at Ultra it is 1, and the upscaler is fed full-resolution reflection
//!    buffers. It is put to 0 at each frame while the active tier is Ultra ([`sync`]); when the tier
//!    leaves Ultra the layer's own 0 is taken back to 1 (what the title's static value and its tick
//!    give below Ultra), and a switch the layer never wrote is never written.
//! 3. The title's indirect dispatches of eight programs of the reflections and the ray binning can
//!    pass the host's limit in x at Ultra's resolution. By default they execute in parts.
//!    A verified lower tier removes the need to clamp the dispatch.
//! 4. At Ultra the reset sets the first of each pair of tile pointer arrays (buffer and view) to the
//!    second's pointers and `sr_destroy` frees both arrays: every pointer twice, at each frame
//!    reset and at exit. The aliased pointers of the first array are cleared at the entry of
//!    `sr_destroy` ([`before_destroy`]), where it frees a null pointer without a call.
//!
//! Strict fail-safe. Every address and byte of the table (`larp_game::hooks::Q3Guard`) is checked
//! against the image before anything is written or placed ([`verify`]); the two hooks are placed
//! before the first write; a failure disables title changes but retains safe dispatches. A log line
//! names the address ([`install`] in `apps/larp` `hooks.rs`). Later writes check again: the
//! vectors only over the exact `[1, 1, 1, 1]`, the switch only from 0 or 1 with the tier one of the
//! title's four, a tile pointer only where it is the same non-null pointer as its pair's.
//!
//! Re-created for Legend from the behaviour of sov87's Ultra RT 2.0 (PR #282, as shipped in
//! RicerBoy/DropItLikeItsHot 3cce948, GPL-3.0-or-later); the title's addresses and bytes here were
//! each read in Ghidra from the executable (protocol: `legend-run/reports/v033-gfx-phase2/G10/`).

use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU8, Ordering};
use std::sync::{Mutex, OnceLock, TryLockError};

use larp_game::hooks::{Function, Q3Guard};

/// What the Ultra row's five vectors hold in the title.
pub const STOCK_VEC: [f32; 4] = [1.0; 4];
/// The roughness vectors' replacement: the title's own fallback for lanes that are equal (its
/// global at title+0x61720A0 holds this), so the fill reads what it falls back to without it.
pub const SAFE_ROUGHNESS: [f32; 4] = [1.0, 2.0, 1.0, 1.0];
/// The remap vectors' replacement: the High row's three (`+0x80`, `+0x90`, `+0xA0`).
pub const SAFE_REMAP: [f32; 4] = [0.0, 0.25, 0.0, 0.0];

/// Whether the guard is asked: on unless `LARP_RT_Q3_NAN_GUARD=0` (read once).
pub fn asked() -> bool {
    static ASKED: OnceLock<bool> = OnceLock::new();
    *ASKED.get_or_init(|| larp_core::switch::on_by_default("LARP_RT_Q3_NAN_GUARD"))
}

/// The image the guard is armed for and its table; set once, last, by [`arm`].
struct Armed {
    base: usize,
    table: &'static Q3Guard,
}

static ARMED: OnceLock<Armed> = OnceLock::new();
/// Cleared by [`disable`]: the hooks of an armed guard then do nothing.
static ON: AtomicBool = AtomicBool::new(false);

/// What the layer did to the switch and what it has said, between frames.
#[derive(Debug, Default)]
struct State {
    /// We wrote the last observed 1 -> 0. A title write of the same value is indistinguishable.
    forced: bool,
    /// Whether the switch was last said to be put to Ultra's value (`true`) or back (`false`).
    logged: Option<bool>,
    said_odd: bool,
}

static STATE: Mutex<State> = Mutex::new(State {
    forced: false,
    logged: None,
    said_odd: false,
});

/// The title's code or data differs from the table's, or is out of reach: why.
pub type Refusal = String;

unsafe fn get<T: Copy>(base: usize, rva: usize) -> T {
    // SAFETY: the caller's: `base + rva` is mapped and holds a `T`.
    unsafe { ((base + rva) as *const T).read_unaligned() }
}

unsafe fn bytes<'a>(base: usize, rva: usize, len: usize) -> &'a [u8] {
    // SAFETY: the caller's: `base + rva .. + len` is mapped.
    unsafe { std::slice::from_raw_parts((base + rva) as *const u8, len) }
}

/// Checks the table against the image at `base`, reading only. `Ok` only if every vector is the
/// stock `[1, 1, 1, 1]`, the tier a value the title's four tiers have, the switch 0 or 1, every
/// tile pointer 0 (as before the first reset), the tier and switch addresses aligned for atomic
/// access, and both functions' entry bytes the table's.
///
/// # Safety
/// `base` is the mapped image the table is for (its hash), and nothing writes it concurrently.
pub unsafe fn verify(base: usize, t: &Q3Guard) -> Result<(), Refusal> {
    for rva in t.ultra_roughness.into_iter().chain(t.ultra_remap) {
        // SAFETY: the caller's image.
        let found: [f32; 4] = unsafe { get(base, rva) };
        if found.map(f32::to_bits) != STOCK_VEC.map(f32::to_bits) {
            return Err(format!(
                "the Ultra row's vector at title+{rva:#x} is {found:?}, not {STOCK_VEC:?}"
            ));
        }
    }
    if !(base + t.active_gi_tier).is_multiple_of(4) {
        return Err(format!(
            "the active tier at title+{:#x} is not 4-byte aligned",
            t.active_gi_tier
        ));
    }
    // SAFETY: the caller's image.
    let tier: i32 = unsafe { get(base, t.active_gi_tier) };
    if !(0..=3).contains(&tier) {
        return Err(format!(
            "the active tier at title+{:#x} is {tier}, not 0..=3",
            t.active_gi_tier
        ));
    }
    // SAFETY: the caller's image.
    let mode: u8 = unsafe { get(base, t.upscale_mode) };
    if mode > 1 {
        return Err(format!(
            "the upscale switch at title+{:#x} is {mode}, not 0 or 1",
            t.upscale_mode
        ));
    }
    for rva in [t.tile_buf_a, t.tile_view_a, t.tile_buf_b, t.tile_view_b] {
        // SAFETY: the caller's image.
        let pointers: [u64; 3] = unsafe { get(base, rva) };
        if pointers != [0; 3] {
            return Err(format!(
                "the tile pointers at title+{rva:#x} are {pointers:x?}, not zero before the first reset"
            ));
        }
    }
    for (name, f) in [
        ("sr_frame_update", &t.sr_frame_update),
        ("sr_destroy", &t.sr_destroy),
    ] {
        // SAFETY: the caller's image.
        let found = unsafe { bytes(base, f.rva, f.entry.len()) };
        if found != f.entry {
            return Err(format!(
                "{name} at title+{:#x} starts {found:02x?}, not {:02x?}",
                f.rva, f.entry
            ));
        }
    }
    Ok(())
}

/// Makes the Ultra row's five vectors finite, each only over the exact stock `[1, 1, 1, 1]`:
/// the count written.
///
/// # Safety
/// As [`verify`]; the table's data is writable (`.data`) and no title code runs yet.
pub unsafe fn guard_table(base: usize, t: &Q3Guard) -> usize {
    let mut written = 0;
    let vectors = t
        .ultra_roughness
        .map(|rva| (rva, SAFE_ROUGHNESS))
        .into_iter()
        .chain(t.ultra_remap.map(|rva| (rva, SAFE_REMAP)));
    for (rva, safe) in vectors {
        // SAFETY: the caller's image.
        let found: [f32; 4] = unsafe { get(base, rva) };
        if found.map(f32::to_bits) == STOCK_VEC.map(f32::to_bits) {
            // SAFETY: writable data of the image; four floats.
            unsafe { ((base + rva) as *mut [f32; 4]).write_unaligned(safe) };
            written += 1;
        }
    }
    written
}

/// The whole of the install, short of arming: [`verify`], then `place` for `sr_destroy` (the hook
/// that stops the double free) and, only if that worked, for `sr_frame_update`, and only if both
/// worked [`guard_table`]: the count of vectors made finite. Any refusal or failure returns before
/// the next step, so a failed hook leaves the image as it is.
///
/// # Safety
/// As [`verify`]; `place` hooks the function it is given in the image at `base`, and no title code
/// runs yet.
pub unsafe fn prepare(
    base: usize,
    t: &Q3Guard,
    mut place: impl FnMut(&Function, Hook) -> Result<(), String>,
) -> Result<usize, Refusal> {
    // SAFETY: the caller's.
    unsafe { verify(base, t) }?;
    place(&t.sr_destroy, Hook::Destroy).map_err(|e| {
        format!(
            "sr_destroy at title+{:#x} not hooked: {e}",
            t.sr_destroy.rva
        )
    })?;
    place(&t.sr_frame_update, Hook::FrameUpdate).map_err(|e| {
        format!(
            "sr_frame_update at title+{:#x} not hooked: {e}",
            t.sr_frame_update.rva
        )
    })?;
    // SAFETY: verified above; the caller's image.
    Ok(unsafe { guard_table(base, t) })
}

/// Which of the two hooks [`prepare`] asks `place` for.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Hook {
    Destroy,
    FrameUpdate,
}

/// Arms the guard after [`verify`] passed, both hooks were placed, and [`guard_table`] ran: the
/// hooks now act. `Err` if armed before.
pub fn arm(base: usize, table: &'static Q3Guard) -> Result<(), Refusal> {
    ARMED
        .set(Armed { base, table })
        .map_err(|_| "the Q3 guard was armed before".to_owned())?;
    ON.store(true, Ordering::Release);
    Ok(())
}

/// Turns the armed guard's hooks into no-ops (a hook placed and a later step failed).
pub fn disable() {
    ON.store(false, Ordering::Release);
    larp_gpu::set_q3_indirect_split(true);
}

/// What one frame's [`sync`] did.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Synced {
    /// Unknown tier: leave title memory alone and split potentially oversized dispatches.
    OddTier(i32),
    /// The switch holds neither 0 nor 1: left alone.
    OddSwitch(u8),
    /// At the tier (`ultra`: 3), the switch was written.
    Wrote { ultra: bool, mode: u8 },
    /// At the tier, nothing needed writing.
    Kept { ultra: bool },
}

/// One frame's step, on the image at `base`: at Ultra the switch is put to 0 (from 1), below it the
/// layer's own 0 is taken back to 1, and the dispatch split follows the tier. One-byte and aligned
/// four-byte atomic accesses.
///
/// # Safety
/// `base` is the mapped image `t` was verified for.
unsafe fn sync_with(base: usize, t: &Q3Guard, state: &mut State) -> Synced {
    // SAFETY: verified, 4-byte aligned address of the image's data.
    let tier = unsafe { AtomicI32::from_ptr((base + t.active_gi_tier) as *mut i32) }
        .load(Ordering::Relaxed);
    // The D3D12 bound depends on the active tier alone. Even an unexpected
    // upscaler byte must not disable it. Only a known lower tier opts out.
    let ultra = tier == 3;
    larp_gpu::set_q3_indirect_split(!(0..=2).contains(&tier));
    if !(0..=3).contains(&tier) {
        return Synced::OddTier(tier);
    }
    // SAFETY: a byte of the image's data.
    let mode = unsafe { AtomicU8::from_ptr((base + t.upscale_mode) as *mut u8) };
    let now = mode.load(Ordering::Relaxed);
    if now > 1 {
        state.forced = false;
        return Synced::OddSwitch(now);
    }
    // The timecycle can select zero itself. Only undo a transition we made,
    // and never overwrite a different value observed since the load above.
    if ultra && now == 1 {
        state.forced = mode
            .compare_exchange(1, 0, Ordering::Relaxed, Ordering::Relaxed)
            .is_ok();
        if state.forced {
            return Synced::Wrote { ultra, mode: 0 };
        }
    } else if !ultra
        && std::mem::take(&mut state.forced)
        && now == 0
        && mode
            .compare_exchange(0, 1, Ordering::Relaxed, Ordering::Relaxed)
            .is_ok()
    {
        return Synced::Wrote { ultra, mode: 1 };
    }
    Synced::Kept { ultra }
}

/// At each frame (the entry of `sr_frame_update`): [`sync_with`] for the armed image. Never waits
/// for the state's lock: a frame that finds it held is skipped.
pub fn on_frame_update() {
    if !ON.load(Ordering::Acquire) {
        return;
    }
    let Some(armed) = ARMED.get() else { return };
    let mut state = match STATE.try_lock() {
        Ok(s) => s,
        Err(TryLockError::Poisoned(e)) => e.into_inner(),
        Err(TryLockError::WouldBlock) => {
            larp_gpu::set_q3_indirect_split(true);
            return;
        }
    };
    // SAFETY: `armed` holds the verified image and its table.
    let step = unsafe { sync_with(armed.base, armed.table, &mut state) };
    match step {
        Synced::Wrote { ultra, mode } if state.logged != Some(ultra) => {
            state.logged = Some(ultra);
            tracing::info!(
                ultra,
                upscale_mode = mode,
                "Q3 guard: the SR upscale switch put to {mode} (0 = full-resolution direct path, 1 = half-resolution upscaler)"
            );
        }
        Synced::OddTier(tier) if !state.said_odd => {
            state.said_odd = true;
            tracing::warn!(
                tier,
                "Q3 guard: the active GI tier is not one of the title's four; the switch is left alone"
            );
        }
        Synced::OddSwitch(now) if !state.said_odd => {
            state.said_odd = true;
            tracing::warn!(
                now,
                "Q3 guard: the SR upscale switch is neither 0 nor 1; left alone"
            );
        }
        _ => {}
    }
}

/// Clears `A[i]` wherever `A[i] != 0 && A[i] == B[i]`, for the tile buffers and the tile views, of
/// the three entries each: the count cleared.
///
/// # Safety
/// `base` is the mapped image `t` was verified for, and the title is at the entry of `sr_destroy`
/// (nothing else writes the arrays).
unsafe fn clear_aliased(base: usize, t: &Q3Guard) -> usize {
    let mut cleared = 0;
    for (a, b) in [(t.tile_buf_a, t.tile_buf_b), (t.tile_view_a, t.tile_view_b)] {
        for i in 0..3 {
            let at = base + a + 8 * i;
            // SAFETY: eight bytes of the image's data, three entries of an array.
            let (pa, pb) = unsafe {
                (
                    (at as *const u64).read_unaligned(),
                    ((base + b + 8 * i) as *const u64).read_unaligned(),
                )
            };
            if pa != 0 && pa == pb {
                // SAFETY: as above, writable data.
                unsafe { (at as *mut u64).write_unaligned(0) };
                cleared += 1;
            }
        }
    }
    cleared
}

/// At the entry of `sr_destroy`: [`clear_aliased`] for the armed image.
pub fn before_destroy() {
    if !ON.load(Ordering::Acquire) {
        return;
    }
    let Some(armed) = ARMED.get() else { return };
    // SAFETY: `armed` holds the verified image; called on the title's own `sr_destroy`, before it
    // frees the arrays.
    let cleared = unsafe { clear_aliased(armed.base, armed.table) };
    if cleared > 0 {
        tracing::info!(
            "Q3 guard: {cleared} aliased reflection tile pointers cleared before sr_destroy (no double free)"
        );
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    // A small image: the table's offsets are into this buffer.
    const SIZE: usize = 0x400;
    const ENTRY_UPDATE: &[u8] = &[0x56, 0x53, 0x48, 0x83, 0xEC, 0x28];
    const ENTRY_DESTROY: &[u8] = &[0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54];

    static TABLE: Q3Guard = Q3Guard {
        sr_frame_update: Function {
            rva: 0x00,
            entry: ENTRY_UPDATE,
            rip_relative: &[],
        },
        sr_destroy: Function {
            rva: 0x10,
            entry: ENTRY_DESTROY,
            rip_relative: &[],
        },
        ultra_roughness: [0x100, 0x110],
        ultra_remap: [0x120, 0x130, 0x140],
        active_gi_tier: 0x150,
        upscale_mode: 0x158,
        tile_buf_a: 0x200,
        tile_view_a: 0x220,
        tile_buf_b: 0x240,
        tile_view_b: 0x260,
    };

    /// An aligned stand-in for the image with the title's stock values.
    struct Image(Box<[u64]>);

    impl Image {
        fn stock() -> Self {
            let mut m = Image(vec![0u64; SIZE / 8].into_boxed_slice());
            for rva in TABLE.ultra_roughness.into_iter().chain(TABLE.ultra_remap) {
                m.put(rva, STOCK_VEC);
            }
            m.code(TABLE.sr_frame_update.rva, ENTRY_UPDATE);
            m.code(TABLE.sr_destroy.rva, ENTRY_DESTROY);
            m.put(TABLE.active_gi_tier, 1i32);
            m.put(TABLE.upscale_mode, 1u8);
            m
        }
        fn base(&self) -> usize {
            self.0.as_ptr() as usize
        }
        fn put<T: Copy>(&mut self, rva: usize, v: T) {
            // SAFETY: inside the buffer for every offset of the tests.
            unsafe { ((self.base() + rva) as *mut T).write_unaligned(v) }
        }
        fn get<T: Copy>(&self, rva: usize) -> T {
            // SAFETY: as above.
            unsafe { ((self.base() + rva) as *const T).read_unaligned() }
        }
        fn code(&mut self, rva: usize, b: &[u8]) {
            for (i, &x) in b.iter().enumerate() {
                self.put(rva + i, x);
            }
        }
    }

    fn verify_image(m: &Image) -> Result<(), Refusal> {
        // SAFETY: the buffer is the image the table's offsets are into.
        unsafe { verify(m.base(), &TABLE) }
    }

    #[test]
    fn the_stock_image_verifies() {
        assert_eq!(verify_image(&Image::stock()), Ok(()));
    }

    #[test]
    fn any_difference_refuses_with_its_address() {
        // Each vector: a value that is not the stock [1, 1, 1, 1] (even a one-lane difference).
        for rva in TABLE.ultra_roughness.into_iter().chain(TABLE.ultra_remap) {
            let mut m = Image::stock();
            m.put(rva, [1.0f32, 1.0, 1.0, 1.5]);
            let why = verify_image(&m).unwrap_err();
            assert!(why.contains(&format!("{rva:#x}")), "{why}");
        }
        // The tier out of range, the switch not 0 or 1.
        for tier in [-1i32, 4, 255] {
            let mut m = Image::stock();
            m.put(TABLE.active_gi_tier, tier);
            assert!(verify_image(&m).unwrap_err().contains("active tier"));
        }
        let mut m = Image::stock();
        m.put(TABLE.upscale_mode, 2u8);
        assert!(verify_image(&m).unwrap_err().contains("switch"));
        // A tile pointer set already.
        for rva in [
            TABLE.tile_buf_a,
            TABLE.tile_view_a,
            TABLE.tile_buf_b,
            TABLE.tile_view_b,
        ] {
            let mut m = Image::stock();
            m.put(rva + 16, 0x1234u64);
            assert!(verify_image(&m).unwrap_err().contains("tile pointers"));
        }
        // Either function's entry bytes differ in one byte.
        for f in [&TABLE.sr_frame_update, &TABLE.sr_destroy] {
            let mut m = Image::stock();
            let last = f.entry.len() - 1;
            m.put(f.rva + last, f.entry[last] ^ 1);
            let why = verify_image(&m).unwrap_err();
            assert!(why.contains(&format!("{:#x}", f.rva)), "{why}");
        }
    }

    #[test]
    fn a_refused_image_is_never_written_by_verify_and_guard_table_writes_only_exact_stock() {
        let mut m = Image::stock();
        m.put(TABLE.ultra_remap[1], [0.0f32, 0.5, 0.0, 0.0]); // not stock: left as it is
        let before = m.0.clone();
        assert!(verify_image(&m).is_err());
        assert_eq!(m.0, before, "verify reads only");
        // SAFETY: the buffer is the image.
        let written = unsafe { guard_table(m.base(), &TABLE) };
        assert_eq!(written, 4);
        assert_eq!(
            m.get::<[f32; 4]>(TABLE.ultra_remap[1]),
            [0.0, 0.5, 0.0, 0.0]
        );
        assert_eq!(m.get::<[f32; 4]>(TABLE.ultra_roughness[0]), SAFE_ROUGHNESS);
        assert_eq!(m.get::<[f32; 4]>(TABLE.ultra_roughness[1]), SAFE_ROUGHNESS);
        assert_eq!(m.get::<[f32; 4]>(TABLE.ultra_remap[0]), SAFE_REMAP);
        assert_eq!(m.get::<[f32; 4]>(TABLE.ultra_remap[2]), SAFE_REMAP);
    }

    #[test]
    fn prepare_writes_only_after_every_check_and_both_hooks() {
        // A refused image: nothing is placed and nothing written.
        let mut m = Image::stock();
        m.put(TABLE.ultra_remap[2], [1.0f32, 1.0, 1.0, 2.0]);
        let before = m.0.clone();
        let mut asked = Vec::new();
        // SAFETY: the buffer is the image.
        let r = unsafe {
            prepare(m.base(), &TABLE, |_, h| {
                asked.push(h);
                Ok(())
            })
        };
        assert!(r.unwrap_err().contains("0x140"));
        assert!(
            asked.is_empty(),
            "no hook is placed on an image that differs"
        );
        assert_eq!(m.0, before);

        // A hook of sr_destroy that cannot be placed: the whole guard stays off, nothing written.
        let m = Image::stock();
        let before = m.0.clone();
        let mut asked = Vec::new();
        // SAFETY: as above.
        let r = unsafe {
            prepare(m.base(), &TABLE, |_, h| {
                asked.push(h);
                Err("no room".to_owned())
            })
        };
        let why = r.unwrap_err();
        assert!(
            why.contains("sr_destroy") && why.contains("no room"),
            "{why}"
        );
        assert_eq!(
            asked,
            [Hook::Destroy],
            "the update hook is not tried after it"
        );
        assert_eq!(m.0, before);

        // sr_destroy placed, sr_frame_update not: nothing written either.
        let m = Image::stock();
        let before = m.0.clone();
        // SAFETY: as above.
        let r = unsafe {
            prepare(m.base(), &TABLE, |_, h| {
                if h == Hook::Destroy {
                    Ok(())
                } else {
                    Err("refused".to_owned())
                }
            })
        };
        assert!(r.unwrap_err().contains("sr_frame_update"));
        assert_eq!(m.0, before);

        // Both placed: the five vectors are made finite, destroy first.
        let m = Image::stock();
        let mut asked = Vec::new();
        // SAFETY: as above.
        let r = unsafe {
            prepare(m.base(), &TABLE, |_, h| {
                asked.push(h);
                Ok(())
            })
        };
        assert_eq!(r, Ok(5));
        assert_eq!(asked, [Hook::Destroy, Hook::FrameUpdate]);
        assert_eq!(m.get::<[f32; 4]>(TABLE.ultra_roughness[0]), SAFE_ROUGHNESS);
        assert_eq!(m.get::<[f32; 4]>(TABLE.ultra_remap[2]), SAFE_REMAP);
        // Nothing but the five vectors changed.
        let stock = Image::stock();
        let diff = (0..SIZE)
            .filter(|&i| m.get::<u8>(i) != stock.get::<u8>(i))
            .count();
        assert!(diff <= 5 * 16, "{diff} bytes changed");
    }

    #[test]
    fn the_hooks_of_a_guard_that_is_not_armed_do_nothing() {
        // Nothing in this crate's tests arms the guard: both entries return at once.
        on_frame_update();
        before_destroy();
        assert!(!ON.load(Ordering::Acquire));
        assert!(ARMED.get().is_none());
    }

    #[test]
    fn the_safe_vectors_are_finite_and_divide() {
        for v in [SAFE_ROUGHNESS, SAFE_REMAP] {
            assert!(v.iter().all(|x| x.is_finite()));
        }
        // What the title's fill takes the reciprocal of: the remap's high minus its low.
        assert_ne!(SAFE_REMAP[1] - SAFE_REMAP[0], 0.0);
        assert_eq!(
            STOCK_VEC[1] - STOCK_VEC[0],
            0.0,
            "the stock vector divides by zero"
        );
        assert_ne!(SAFE_ROUGHNESS, STOCK_VEC);
    }

    #[test]
    fn the_switch_follows_the_tier_and_a_switch_the_layer_never_wrote_is_left_alone() {
        let mut m = Image::stock();
        let mut st = State::default();
        // SAFETY: the buffer is the image.
        let step = |m: &Image, st: &mut State| unsafe { sync_with(m.base(), &TABLE, st) };
        // Below Ultra with a switch the layer never wrote: no writes, whatever its value.
        for tier in 0..=2i32 {
            for mode in [0u8, 1] {
                m.put(TABLE.active_gi_tier, tier);
                m.put(TABLE.upscale_mode, mode);
                assert_eq!(step(&m, &mut st), Synced::Kept { ultra: false });
                assert_eq!(m.get::<u8>(TABLE.upscale_mode), mode);
                assert!(!larp_gpu::q3_indirect_split());
            }
        }
        // A zero selected by the title must survive a complete visit to Ultra.
        m.put(TABLE.upscale_mode, 0u8);
        for tier in [3i32, 3, 2] {
            m.put(TABLE.active_gi_tier, tier);
            assert_eq!(step(&m, &mut st), Synced::Kept { ultra: tier == 3 });
            assert_eq!(m.get::<u8>(TABLE.upscale_mode), 0);
            assert!(!st.forced);
            assert_eq!(larp_gpu::q3_indirect_split(), tier == 3);
        }
        // Ultra: 1 -> 0, then kept.
        m.put(TABLE.active_gi_tier, 3i32);
        m.put(TABLE.upscale_mode, 1u8);
        assert_eq!(
            step(&m, &mut st),
            Synced::Wrote {
                ultra: true,
                mode: 0
            }
        );
        assert_eq!(m.get::<u8>(TABLE.upscale_mode), 0);
        assert!(larp_gpu::q3_indirect_split());
        assert_eq!(step(&m, &mut st), Synced::Kept { ultra: true });
        // The title's tick writes 1 again: put back at the next frame.
        m.put(TABLE.upscale_mode, 1u8);
        assert_eq!(
            step(&m, &mut st),
            Synced::Wrote {
                ultra: true,
                mode: 0
            }
        );
        // Back below Ultra: the layer's own 0 is taken back to 1 once, then nothing is written.
        m.put(TABLE.active_gi_tier, 2i32);
        assert_eq!(
            step(&m, &mut st),
            Synced::Wrote {
                ultra: false,
                mode: 1
            }
        );
        assert!(!larp_gpu::q3_indirect_split());
        m.put(TABLE.upscale_mode, 0u8); // the title's own 0 now: not ours
        assert_eq!(step(&m, &mut st), Synced::Kept { ultra: false });
        assert_eq!(m.get::<u8>(TABLE.upscale_mode), 0);
        // The safety bound also applies without the optional guard. Keep all
        // changes to the process-wide split in this one test.
        disable();
        assert!(larp_gpu::q3_indirect_split());
        // Unknown tiers leave title memory alone and require the split.
        let mut m = Image::stock();
        let mut st = State::default();
        for tier in [-1i32, 4, 99] {
            m.put(TABLE.active_gi_tier, tier);
            larp_gpu::set_q3_indirect_split(false);
            assert_eq!(step(&m, &mut st), Synced::OddTier(tier));
            assert!(larp_gpu::q3_indirect_split());
            assert_eq!(m.get::<u8>(TABLE.upscale_mode), 1);
        }
        m.put(TABLE.upscale_mode, 7u8);
        for tier in [2i32, 3] {
            m.put(TABLE.active_gi_tier, tier);
            assert_eq!(step(&m, &mut st), Synced::OddSwitch(7));
            assert_eq!(m.get::<u8>(TABLE.upscale_mode), 7);
            assert_eq!(larp_gpu::q3_indirect_split(), tier == 3);
        }
    }

    #[test]
    fn only_a_pointer_that_is_its_pairs_is_cleared() {
        let mut m = Image::stock();
        // Buffers: entry 0 aliased, entry 1 differs, entry 2 both null. Views: entry 0 aliased and
        // entry 2 aliased, entry 1 only A set.
        m.put(TABLE.tile_buf_a, 0xAAAAu64);
        m.put(TABLE.tile_buf_b, 0xAAAAu64);
        m.put(TABLE.tile_buf_a + 8, 0xBBBBu64);
        m.put(TABLE.tile_buf_b + 8, 0xCCCCu64);
        m.put(TABLE.tile_view_a, 0x1111u64);
        m.put(TABLE.tile_view_b, 0x1111u64);
        m.put(TABLE.tile_view_a + 8, 0x2222u64);
        m.put(TABLE.tile_view_a + 16, 0x3333u64);
        m.put(TABLE.tile_view_b + 16, 0x3333u64);
        // SAFETY: the buffer is the image.
        let cleared = unsafe { clear_aliased(m.base(), &TABLE) };
        assert_eq!(cleared, 3);
        assert_eq!(m.get::<u64>(TABLE.tile_buf_a), 0);
        assert_eq!(
            m.get::<u64>(TABLE.tile_buf_b),
            0xAAAA,
            "the second array keeps its pointers"
        );
        assert_eq!(m.get::<u64>(TABLE.tile_buf_a + 8), 0xBBBB);
        assert_eq!(m.get::<u64>(TABLE.tile_view_a), 0);
        assert_eq!(m.get::<u64>(TABLE.tile_view_a + 8), 0x2222);
        assert_eq!(m.get::<u64>(TABLE.tile_view_a + 16), 0);
        assert_eq!(m.get::<u64>(TABLE.tile_view_b + 16), 0x3333);
        // Nothing left to clear the second time.
        // SAFETY: as above.
        assert_eq!(unsafe { clear_aliased(m.base(), &TABLE) }, 0);
    }

    #[test]
    fn the_real_table_meets_the_hook_invariants() {
        let t = larp_game::hooks::hooks(
            "b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93",
        )
        .and_then(|h| h.q3_guard.as_ref())
        .expect("the 1.0.2.1 table");
        for f in [&t.sr_frame_update, &t.sr_destroy] {
            assert!(
                (5..=19).contains(&f.entry.len()),
                "a detour prologue of whole instructions"
            );
            assert!(f.rip_relative.is_empty());
        }
        assert_eq!(t.sr_frame_update.rva, 0x22A_EE0);
        assert_eq!(t.sr_destroy.rva, 0x358_D170);
        // Row 3 of the table at title+0x6B4_D760 (a row is 0x100 bytes) and its five vectors.
        let row3 = 0x6B4_D760 + 3 * 0x100;
        assert_eq!(t.ultra_roughness, [row3 + 0x60, row3 + 0x70]);
        assert_eq!(t.ultra_remap, [row3 + 0x80, row3 + 0x90, row3 + 0xA0]);
        // The tile arrays are three pointers each, apart from each other.
        let mut arrays = [t.tile_buf_a, t.tile_view_a, t.tile_buf_b, t.tile_view_b];
        arrays.sort_unstable();
        assert!(arrays.windows(2).all(|w| w[1] - w[0] >= 24));
    }
}
