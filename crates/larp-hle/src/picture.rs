// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! The controls of the title's picture behind the tab "Color & LUT": its own
//! colour grading, exposure and lens effects, changed where the title hands
//! their numbers on, before its film curve and long before its HUD, and a look
//! (`.cube`, `crate::cube`) over the film curve's result (`larp_gpu::lut`). No
//! shader of the title's is touched, so none is compiled anew.
//!
//! Every control rests at 0, the title's own. While all do, each hook reads
//! one number and returns: the title gets exactly what it made itself. A
//! value is never written over the title's source of it, only over the copy
//! made for this frame; the three switches that have no such copy keep the
//! title's value and give it back.
//!
//! Places for build 1.0.2.1 only, each found in the title's code and its
//! bytes compared before anything is written (`install`).

use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, AtomicUsize, Ordering};

use larp_game::settings::Knob;
use larp_gpu::lut::Holds;
use larp_loader::callhook::{self, Regs};

/// The calls in the title's update of its render packet (`0x14162ddb0`, once a frame),
/// each with its target, by offset in the image: the weather look's strength, the three
/// grading blocks, and the packet once it is filled.
const WEATHER_CALL: (usize, usize) = (0x0162_FCA6, 0x025D_4230);
const GRADE_CALL: (usize, usize) = (0x0163_004B, 0x01F8_E190);
const PACKET_CALL: (usize, usize) = (0x0163_04A1, 0x00CA_40B0);

/// The call that makes the title's tone table (`0x14101c9e0`, for each picture) and the one right
/// behind it. Its second argument's block says, at `TABLE_FOR`, for which screen the table is.
const TABLE_CALL: (usize, usize) = (0x017B_DA73, 0x0101_C9E0);
const TABLE_DONE: (usize, usize) = (0x017B_DA78, 0x04EC_8B40);
const TABLE_FOR: usize = 0x12C;

/// The render packets, their size, and which of them is being filled.
const PACKETS: usize = 0x0918_8CD0;
const PACKET_SIZE: usize = 0x1_1E50;
const PACKET_INDEX: usize = 0x0A21_0D10;

/// In a packet: bloom's share of the picture and its second part (by a mask), the exposure's
/// compensation and its two ends (EV), the film grain's strength and its four enable bytes,
/// and the strengths of the eight vignettes.
const BLOOM: [usize; 2] = [0x14C, 0x150];
const EXPOSURE_LOW: usize = 0x170;
const EXPOSURE_HIGH: usize = 0x174;
const EXPOSURE: usize = 0x188;
const GRAIN: usize = 0x264;
const GRAIN_ON: [usize; 4] = [0x1B6C, 0x1B8C, 0x1BAC, 0x1BCC];
const VIGNETTES: [usize; 8] = [0x1990, 0x19D0, 0x1A10, 0x1A50, 0x1A90, 0x1AD0, 0x1B10, 0x1B50];

/// Bytes the title sets once at its start: whether lens flares and the local exposure are made.
const LENS_FLARES: usize = 0x07B9_4590;
const LOCAL_EXPOSURE: usize = 0x07B9_5860;

/// What there is to do, one bit each; 0 is the title as it is.
const GRADE: u32 = 1;
const PACKET: u32 = 1 << 1;
const WEATHER: u32 = 1 << 2;
const NO_FLARES: u32 = 1 << 3;
const NO_LOCAL: u32 = 1 << 4;
const NO_DOF: u32 = 1 << 5;
const LOOK: u32 = 1 << 6;
/// The title's value of such a switch is kept here and is to be given back.
const FLARES_KEPT: u32 = 1 << 8;
const LOCAL_KEPT: u32 = 1 << 9;
const DOF_KEPT: u32 = 1 << 10;
const KEPT: u32 = FLARES_KEPT | LOCAL_KEPT | DOF_KEPT;

static VALUES: [AtomicI32; Knob::COUNT] = [const { AtomicI32::new(0) }; Knob::COUNT];
static WORK: AtomicU32 = AtomicU32::new(0);
/// The title's own picture is shown for a comparison, whatever the controls say.
static COMPARING: AtomicBool = AtomicBool::new(false);
/// There is a look to lay over the picture.
static LOOK_CHOSEN: AtomicBool = AtomicBool::new(false);
static BASE: AtomicUsize = AtomicUsize::new(0);
/// The bits of `WORK` whose hook is in place.
static PLACED: AtomicU32 = AtomicU32::new(0);
static TRIED: AtomicBool = AtomicBool::new(false);
static FLARES: AtomicU32 = AtomicU32::new(0);
static LOCAL: AtomicU32 = AtomicU32::new(0);
static DOF_MODE: AtomicI32 = AtomicI32::new(0);

fn value(knob: Knob) -> i32 {
    VALUES[knob as usize].load(Ordering::Relaxed)
}

/// The control's new value, from the menu or the settings file: steps from the title's own.
pub fn set(knob: Knob, to: i32) {
    VALUES[knob as usize].store(to, Ordering::Relaxed);
    refresh();
}

/// The title's own picture for as long as this is on.
pub fn compare(on: bool) {
    COMPARING.store(on, Ordering::Relaxed);
    refresh();
}

/// Whether there is a look whose strength counts.
pub(crate) fn look_chosen(there: bool) {
    LOOK_CHOSEN.store(there, Ordering::Relaxed);
    refresh();
}

/// What the control does and which hook does it.
fn bit(knob: Knob) -> u32 {
    match knob {
        Knob::Exposure | Knob::Bloom | Knob::FilmGrain | Knob::Vignette => PACKET,
        Knob::Brightness
        | Knob::Contrast
        | Knob::Shadows
        | Knob::Midtones
        | Knob::Highlights
        | Knob::Saturation
        | Knob::Temperature
        | Knob::Tint => GRADE,
        Knob::WeatherLook => WEATHER,
        Knob::LocalExposure => NO_LOCAL,
        Knob::LensFlares => NO_FLARES,
        Knob::DepthOfField => NO_DOF,
        Knob::LutStrength => LOOK,
    }
}

fn refresh() {
    let wanted = if COMPARING.load(Ordering::Relaxed) {
        0
    } else {
        Knob::ALL.iter().filter(|&&k| value(k) != 0).fold(0, |bits, &k| bits | bit(k))
    };
    // (What is kept is given back by the hook that kept it.)
    let _ = WORK.fetch_update(Ordering::Relaxed, Ordering::Relaxed, |work| Some(work & KEPT | wanted));
    let look = wanted & LOOK != 0 && LOOK_CHOSEN.load(Ordering::Relaxed);
    larp_gpu::lut::strength(if look { part(value(Knob::LutStrength)) } else { 0.0 });
}

/// Whether the title runs without the control's hook: another build, or other bytes there.
pub fn missing(knob: Knob) -> bool {
    TRIED.load(Ordering::Relaxed) && PLACED.load(Ordering::Relaxed) & bit(knob) == 0
}

// What a control's steps mean.

fn exposure_ev(steps: i32) -> f32 {
    steps as f32 / 50.0
}

/// Fine near 0, up to a quarter of the picture's white at either end.
fn lift(steps: i32) -> f32 {
    let part = steps as f32 / 100.0;
    0.25 * part * part.abs()
}

/// A part of the title's own: all of it at 0.
fn times(steps: i32) -> f32 {
    1.0 + steps as f32 / 100.0
}

/// Of the dark, middle or bright parts. No mix of the three turns a darker tone into a
/// brighter one up to this range (computed with the title's own shader, with `BORDERS`).
fn zone_ev(steps: i32) -> f32 {
    0.6 * steps as f32 / 100.0
}

/// How much of the look is laid over the picture.
fn part(steps: i32) -> f32 {
    steps as f32 / 100.0
}

fn kelvin(steps: i32) -> f32 {
    30.0 * steps as f32
}

fn tint(steps: i32) -> f32 {
    steps as f32 / 200.0
}

/// What a control set to `steps` amounts to, for the menu's explanation; nothing for a switch.
pub fn meaning(knob: Knob, steps: i32) -> Option<String> {
    Some(match knob {
        Knob::Exposure => format!("{:+.2} EV", exposure_ev(steps)),
        Knob::Brightness => format!("{:+.3}", lift(steps)),
        Knob::Shadows | Knob::Midtones | Knob::Highlights => format!("{:+.2} EV", zone_ev(steps)),
        Knob::Contrast | Knob::Saturation | Knob::Bloom | Knob::WeatherLook => format!("{} %", 100 + steps),
        Knob::Temperature => format!("{} K", NEUTRAL_KELVIN + kelvin(steps)),
        Knob::Tint => format!("{:+.2}", tint(steps)),
        Knob::LutStrength => format!("{steps} %"),
        Knob::LocalExposure | Knob::LensFlares | Knob::DepthOfField | Knob::FilmGrain | Knob::Vignette => return None,
    })
}

// The title's grading blocks.

/// Its first block, 0x194 bytes: four groups (all tones, shadows, midtones, highlights) of 24
/// floats, the borders between the last three, and whether it is on. A group: an offset, a
/// gamma, a gain, a saturation and a contrast of four floats each (red, green, blue, all) and
/// the tone the contrast turns around.
type Tones = [u32; 101];
const GROUP: usize = 24;
const OFFSET: usize = 3;
const GAIN: usize = 11;
const SATURATION: usize = 15;
const CONTRAST: usize = 19;
const TONES_ON: usize = 100;
/// Where shadows end and highlights begin when the title's own block is off (scene light;
/// middle grey is 0.18).
const BORDERS: [f32; 3] = [0.05, 0.2, 2.0];

/// Its white balance, 0x88 bytes: whether it is on, the temperature, the tint and the
/// temperature that is neutral; the rest is a part of its own, left as it is.
type Balance = [u32; 34];
const BALANCE_ON: usize = 2;
const KELVIN: usize = 3;
const TINT: usize = 4;
const KELVIN_NEUTRAL: usize = 5;
const NEUTRAL_KELVIN: f32 = 6500.0;

/// The block that changes nothing.
fn neutral_tones() -> Tones {
    let mut tones = [0; 101];
    for group in 0..4 {
        for i in 4..20 {
            tones[group * GROUP + i] = 1.0f32.to_bits();
        }
        tones[group * GROUP + 20] = 0.18f32.to_bits();
    }
    for (i, border) in BORDERS.iter().enumerate() {
        tones[96 + i] = border.to_bits();
    }
    tones
}

fn with(at: &mut u32, change: impl Fn(f32) -> f32) {
    *at = change(f32::from_bits(*at)).to_bits();
}

/// The controls put on top of the title's block (on the neutral one while the title's is off).
fn grade_tones(tones: &mut Tones, of: impl Fn(Knob) -> i32) -> bool {
    use Knob::{Brightness, Contrast, Highlights, Midtones, Saturation, Shadows};
    if [Brightness, Contrast, Shadows, Midtones, Highlights, Saturation].into_iter().all(|k| of(k) == 0) {
        return false;
    }
    if tones[TONES_ON] & 0xFF == 0 {
        *tones = neutral_tones();
    }
    with(&mut tones[OFFSET], |v| v + lift(of(Brightness)));
    with(&mut tones[CONTRAST], |v| v * times(of(Contrast)));
    with(&mut tones[SATURATION], |v| v * times(of(Saturation)));
    for (group, knob) in [Shadows, Midtones, Highlights].into_iter().enumerate() {
        with(&mut tones[(group + 1) * GROUP + GAIN], |v| v * zone_ev(of(knob)).exp2());
    }
    tones[TONES_ON] = tones[TONES_ON] & !0xFF | 1;
    true
}

fn grade_balance(balance: &mut Balance, of: impl Fn(Knob) -> i32) -> bool {
    let (warmer, tinted) = (kelvin(of(Knob::Temperature)), tint(of(Knob::Tint)));
    if warmer == 0.0 && tinted == 0.0 {
        return false;
    }
    if balance[BALANCE_ON] == 0 {
        balance[BALANCE_ON..].fill(0);
        balance[KELVIN] = NEUTRAL_KELVIN.to_bits();
        balance[KELVIN_NEUTRAL] = NEUTRAL_KELVIN.to_bits();
        balance[BALANCE_ON] = 1;
    }
    with(&mut balance[KELVIN], |v| (v + warmer).clamp(1_700.0, 15_000.0));
    with(&mut balance[TINT], |v| v + tinted);
    true
}

/// Before the grading blocks are taken over (`rdx`, `r8`, `r9`): the title's first and third
/// go on as changed copies, its second as it is.
unsafe extern "C" fn before_grade(regs: *mut Regs) {
    if WORK.load(Ordering::Relaxed) & GRADE == 0 {
        return;
    }
    // The call copies them before it returns, and only the title's update makes it.
    static COPIES: Mutex<(Tones, Balance)> = Mutex::new(([0; 101], [0; 34]));
    let mut copies = COPIES.lock().unwrap_or_else(|e| e.into_inner());
    // SAFETY: the thunk's registers; the title's two blocks of these sizes, as its own copy reads them.
    unsafe {
        let regs = &mut *regs;
        copies.0 = (regs.rdx as *const Tones).read_unaligned();
        copies.1 = (regs.r9 as *const Balance).read_unaligned();
        if grade_tones(&mut copies.0, value) {
            regs.rdx = (&raw const copies.0) as u64;
        }
        if grade_balance(&mut copies.1, value) {
            regs.r9 = (&raw const copies.1) as u64;
        }
    }
}

/// Before the strength of the weather's look (its second argument) is taken over.
unsafe extern "C" fn before_weather(regs: *mut Regs) {
    if WORK.load(Ordering::Relaxed) & WEATHER != 0 {
        // SAFETY: called by the thunk with its registers.
        unsafe {
            let strength = callhook::float_argument(regs, 1);
            strength.write(strength.read() * times(value(Knob::WeatherLook)));
        }
    }
}

/// The controls put into a filled packet.
///
/// # Safety
/// `packet` is a render packet (or a block of its size) that nothing else uses now.
unsafe fn change_packet(packet: *mut u8, of: impl Fn(Knob) -> i32) {
    // SAFETY: offsets inside the packet.
    let at = |offset: usize| unsafe { packet.add(offset).cast::<f32>() };
    // SAFETY: as above.
    unsafe {
        let bloom = times(of(Knob::Bloom));
        if bloom != 1.0 {
            for part in BLOOM.map(at) {
                // A share of the picture: never more than all of it.
                let own = part.read_unaligned();
                part.write_unaligned((own * bloom).min(own.max(1.0)));
            }
        }
        let ev = exposure_ev(of(Knob::Exposure));
        if ev != 0.0 {
            // The end it moves towards moves along, else the title's limit takes it back at night.
            let end = at(if ev > 0.0 { EXPOSURE_HIGH } else { EXPOSURE_LOW });
            for field in [at(EXPOSURE), end] {
                field.write_unaligned(field.read_unaligned() + ev);
            }
        }
        if of(Knob::FilmGrain) != 0 {
            at(GRAIN).write_unaligned(0.0);
            for on in GRAIN_ON {
                packet.add(on).write(0);
            }
        }
        if of(Knob::Vignette) != 0 {
            for strength in VIGNETTES.map(at) {
                strength.write_unaligned(0.0);
            }
        }
    }
}

/// One of the title's switches held off while `to_do` has the bit `off`, its own value kept
/// (`kept`) and given back afterwards.
///
/// # Safety
/// `at` is the title's byte.
unsafe fn hold_off(at: *mut u8, to_do: &AtomicU32, off: u32, kept: u32, own: &AtomicU32) {
    let work = to_do.load(Ordering::Relaxed);
    // SAFETY: the caller's byte.
    unsafe {
        let now = at.read_volatile();
        if work & off != 0 {
            if work & kept == 0 || now != 0 {
                own.store(u32::from(now), Ordering::Relaxed);
                to_do.fetch_or(kept, Ordering::Relaxed);
                at.write_volatile(0);
            }
        } else if work & kept != 0 {
            if now == 0 {
                at.write_volatile(own.load(Ordering::Relaxed) as u8);
            }
            to_do.fetch_and(!kept, Ordering::Relaxed);
        }
    }
}

/// Before the filled packet (`rcx`) goes on to be drawn.
unsafe extern "C" fn before_packet(regs: *mut Regs) {
    let work = WORK.load(Ordering::Relaxed);
    if work & (PACKET | NO_FLARES | NO_LOCAL | FLARES_KEPT | LOCAL_KEPT) == 0 {
        return;
    }
    let base = BASE.load(Ordering::Relaxed);
    // SAFETY: places of the title's image, whose build was compared (`install`); its packet.
    unsafe {
        hold_off((base + LENS_FLARES) as *mut u8, &WORK, NO_FLARES, FLARES_KEPT, &FLARES);
        hold_off((base + LOCAL_EXPOSURE) as *mut u8, &WORK, NO_LOCAL, LOCAL_KEPT, &LOCAL);
        let packet = (*regs).rcx as usize;
        let index = ((base + PACKET_INDEX) as *const i32).read_volatile();
        if work & PACKET != 0 && (0..8).contains(&index) && packet == base + PACKETS + index as usize * PACKET_SIZE {
            change_packet(packet as *mut u8, value);
        }
    }
}

/// The title's camera frame is done: the depth of field taken out of it, or its manager's mode
/// given back.
///
/// # Safety
/// `frame` is the title's camera frame and `base` its image of the build compared.
pub(crate) unsafe fn camera_frame(base: usize, frame: *mut u8) {
    let work = WORK.load(Ordering::Relaxed);
    if work & (NO_DOF | DOF_KEPT) == 0 {
        return;
    }
    // SAFETY: the caller's.
    unsafe {
        let Some(mode) = crate::benchflight::depth_of_field_mode(base) else { return };
        let now = mode.read_unaligned();
        if work & NO_DOF != 0 {
            if now != 0 {
                DOF_MODE.store(now, Ordering::Relaxed);
                WORK.fetch_or(DOF_KEPT, Ordering::Relaxed);
            }
            crate::benchflight::disable_depth_of_field(base, frame);
        } else {
            if now == 0 {
                mode.write_unaligned(DOF_MODE.load(Ordering::Relaxed));
            }
            WORK.fetch_and(!DOF_KEPT, Ordering::Relaxed);
        }
    }
}

unsafe extern "C" fn before_camera_frame(regs: *mut Regs) {
    if WORK.load(Ordering::Relaxed) & (NO_DOF | DOF_KEPT) == 0 {
        return;
    }
    // SAFETY: the thunk's registers: `rcx` is the camera frame.
    unsafe {
        let frame = (*regs).rcx as *mut u8;
        if !frame.is_null() {
            camera_frame(BASE.load(Ordering::Relaxed), frame);
        }
    }
}

/// What the tone table about to be made holds, by the block the title makes it from; none for
/// a kind of screen no look is made for (the title then keeps its own picture).
fn table_for(mode: u32) -> Option<Holds> {
    match mode {
        // Rec.709 with gamma 2.4, and linear light in Rec.709 for HDR10: the two it uses here.
        0 => Some(Holds::Screen),
        4 => Some(Holds::Light),
        _ => None,
    }
}

/// Before the title makes its tone table (`rdx`: the block it is made from).
unsafe extern "C" fn before_table(regs: *mut Regs) {
    if !larp_gpu::lut::wanted() {
        return;
    }
    // SAFETY: the thunk's registers; the title's block, which the call reads further than that.
    let mode = unsafe { (((*regs).rdx as usize + TABLE_FOR) as *const u32).read_unaligned() };
    if let Some(holds) = table_for(mode) {
        larp_gpu::lut::next_is_the_table(holds);
    }
}

/// After it, before the title's next call.
unsafe extern "C" fn after_table(_regs: *mut Regs) {
    if larp_gpu::lut::wanted() {
        larp_gpu::lut::table_done();
    }
}

/// Puts the hooks in, each only if the title's bytes there are the ones known; without one its
/// controls do nothing and say so.
///
/// # Safety
/// `base` is the mapped title image and no title thread runs yet.
pub unsafe fn install(blake3_hex: &str, base: usize) {
    TRIED.store(true, Ordering::Relaxed);
    if !blake3_hex.eq_ignore_ascii_case(crate::benchflight::FRAME_BUILD) {
        tracing::warn!("picture: not for this build of the title, its colours stay as they are");
        return;
    }
    BASE.store(base, Ordering::Relaxed);
    let place = |bits: u32, what: &str, hooked: Result<(), String>| match hooked {
        Ok(()) => {
            PLACED.fetch_or(bits, Ordering::Relaxed);
        }
        Err(e) => tracing::warn!(error = e, "picture: {what} not hooked, the title's own stays"),
    };
    let call = |(site, target): (usize, usize), before: callhook::Before| {
        // SAFETY: the caller's promise; the five bytes are compared first.
        unsafe { callhook::redirect_call(base + site, base + target, before) }.map_err(|e| e.to_string())
    };
    place(WEATHER, "the weather's look", call(WEATHER_CALL, before_weather));
    place(GRADE, "the colour grading", call(GRADE_CALL, before_grade));
    place(PACKET | NO_FLARES | NO_LOCAL, "the render packet", call(PACKET_CALL, before_packet));
    // (Both or none: the second says where the first ends.)
    let table = call(TABLE_DONE, after_table).and_then(|()| call(TABLE_CALL, before_table));
    place(LOOK, "the tone table", table);
    // (The benchmark's hook is at the same place and then calls `camera_frame` itself.)
    let camera = if crate::benchflight::frame_hooked() {
        Ok(())
    } else {
        // SAFETY: the caller's promise; the prologue is compared first.
        unsafe { crate::benchflight::hook_camera_frame(base, before_camera_frame) }
    };
    place(NO_DOF, "the camera's frame", camera);
    println!(
        "picture        colour, exposure and lens controls ready ({} of 5 places), at the title's own until changed (F10)",
        [WEATHER, GRADE, PACKET, NO_DOF, LOOK].iter().filter(|&&b| PLACED.load(Ordering::Relaxed) & b != 0).count()
    );
}

#[cfg(test)]
mod tests {
    use super::*;

    fn f(bits: u32) -> f32 {
        f32::from_bits(bits)
    }

    fn near(a: f32, b: f32) {
        assert!((a - b).abs() < 1e-4, "{a} is not {b}");
    }

    /// The tones as the title would hand them on, each number another one.
    fn some_tones(on: u32) -> Tones {
        let mut t: Tones = std::array::from_fn(|i| (0.5 + i as f32 / 100.0).to_bits());
        t[TONES_ON] = 0xABCD_EF00 | on;
        t
    }

    #[test]
    fn at_zero_nothing_is_touched() {
        let none = |_| 0;
        for on in [0, 1] {
            let mut tones = some_tones(on);
            assert!(!grade_tones(&mut tones, none));
            assert_eq!(tones, some_tones(on));
            let balance: Balance = std::array::from_fn(|i| i as u32 * 7 * on);
            let mut same = balance;
            assert!(!grade_balance(&mut same, none));
            assert_eq!(same, balance);
        }
        let packet: Vec<u8> = (0..PACKET_SIZE).map(|i| (i * 31 % 251) as u8).collect();
        let mut same = packet.clone();
        // SAFETY: a block of a packet's size.
        unsafe { change_packet(same.as_mut_ptr(), none) };
        assert!(same == packet);
        // What the steps mean at 0 is what leaves the title's number as it is.
        assert_eq!((exposure_ev(0), lift(0), times(0), zone_ev(0).exp2(), kelvin(0), tint(0)), (0.0, 0.0, 1.0, 1.0, 0.0, 0.0));
    }

    #[test]
    fn each_control_has_a_hook_and_the_default_has_no_work() {
        let all = GRADE | PACKET | WEATHER | NO_FLARES | NO_LOCAL | NO_DOF | LOOK;
        assert_eq!(Knob::ALL.iter().fold(0, |b, &k| b | bit(k)), all);
        assert_eq!(all & KEPT, 0);
        for k in Knob::ALL {
            assert_eq!(bit(k).count_ones(), 1);
            let a_switch = matches!(k, Knob::LocalExposure | Knob::LensFlares | Knob::DepthOfField | Knob::FilmGrain | Knob::Vignette);
            assert_eq!(meaning(k, 1).is_none(), a_switch, "{k:?}");
        }
    }

    #[test]
    fn the_tones_are_put_on_top_of_the_titles() {
        let of = |k| match k {
            Knob::Brightness => 50,
            Knob::Contrast => -25,
            Knob::Saturation => 30,
            Knob::Shadows => 100,
            Knob::Highlights => -100,
            _ => 0,
        };
        // The title's block is off: on top of the one that changes nothing.
        let mut t = some_tones(0);
        assert!(grade_tones(&mut t, of));
        near(f(t[OFFSET]), 0.0625);
        near(f(t[CONTRAST]), 0.75);
        near(f(t[SATURATION]), 1.3);
        near(f(t[GROUP + GAIN]), 0.6f32.exp2());
        near(f(t[2 * GROUP + GAIN]), 1.0);
        near(f(t[3 * GROUP + GAIN]), (-0.6f32).exp2());
        assert_eq!([f(t[96]), f(t[97]), f(t[98])], BORDERS);
        assert_eq!(t[TONES_ON] & 0xFF, 1);
        // It is on: its numbers, changed, and everything else as it was.
        let own = some_tones(1);
        let mut t = own;
        assert!(grade_tones(&mut t, of));
        near(f(t[OFFSET]), f(own[OFFSET]) + 0.0625);
        near(f(t[CONTRAST]), f(own[CONTRAST]) * 0.75);
        let changed: Vec<usize> = (0..101).filter(|&i| t[i] != own[i]).collect();
        assert_eq!(changed, [OFFSET, SATURATION, CONTRAST, GROUP + GAIN, 3 * GROUP + GAIN]);
    }

    #[test]
    fn the_white_balance_is_put_on_top_of_the_titles() {
        let warmer = |k| if k == Knob::Temperature { 100 } else { 0 };
        let greener = |k| if k == Knob::Tint { -100 } else { 0 };
        let mut b: Balance = [9; 34];
        b[BALANCE_ON] = 0;
        assert!(grade_balance(&mut b, warmer));
        assert_eq!((b[BALANCE_ON], f(b[KELVIN]), f(b[TINT]), f(b[KELVIN_NEUTRAL])), (1, 9500.0, 0.0, 6500.0));
        assert_eq!((b[0], b[1]), (9, 9), "what is before it stays");
        assert!(b[6..].iter().all(|&v| v == 0));
        let mut b: Balance = [1.5f32.to_bits(); 34];
        b[KELVIN] = 4000.0f32.to_bits();
        assert!(grade_balance(&mut b, greener));
        assert_eq!((f(b[KELVIN]), f(b[TINT]), f(b[KELVIN_NEUTRAL])), (4000.0, 1.0, 1.5));
    }

    #[test]
    fn the_packet_gets_exposure_bloom_grain_and_vignette() {
        let mut packet = vec![0u8; PACKET_SIZE];
        let put = |p: &mut [u8], at: usize, v: f32| p[at..at + 4].copy_from_slice(&v.to_le_bytes());
        let get = |p: &[u8], at: usize| f32::from_le_bytes(p[at..at + 4].try_into().unwrap());
        for (at, v) in [(BLOOM[0], 0.04), (BLOOM[1], 0.8), (EXPOSURE, 1.0), (EXPOSURE_LOW, -3.0), (EXPOSURE_HIGH, 5.0), (GRAIN, 0.3)] {
            put(&mut packet, at, v);
        }
        for at in VIGNETTES {
            put(&mut packet, at, 0.7);
        }
        for at in GRAIN_ON {
            packet[at] = 1;
        }
        let own = packet.clone();
        let changed = |of: &dyn Fn(Knob) -> i32| {
            let mut p = own.clone();
            // SAFETY: a block of a packet's size.
            unsafe { change_packet(p.as_mut_ptr(), of) };
            p
        };
        let p = changed(&|k| if k == Knob::Bloom { 100 } else { 0 });
        near(get(&p, BLOOM[0]), 0.08);
        near(get(&p, BLOOM[1]), 1.0);
        let p = changed(&|k| if k == Knob::Bloom { -100 } else { 0 });
        assert_eq!((get(&p, BLOOM[0]), get(&p, BLOOM[1])), (0.0, 0.0));
        let p = changed(&|k| if k == Knob::Exposure { 50 } else { 0 });
        assert_eq!((get(&p, EXPOSURE), get(&p, EXPOSURE_LOW), get(&p, EXPOSURE_HIGH)), (2.0, -3.0, 6.0));
        let p = changed(&|k| if k == Knob::Exposure { -100 } else { 0 });
        assert_eq!((get(&p, EXPOSURE), get(&p, EXPOSURE_LOW), get(&p, EXPOSURE_HIGH)), (-1.0, -5.0, 5.0));
        let p = changed(&|k| i32::from(matches!(k, Knob::FilmGrain | Knob::Vignette)));
        assert!(VIGNETTES.iter().all(|&at| get(&p, at) == 0.0) && GRAIN_ON.iter().all(|&at| p[at] == 0));
        assert_eq!(get(&p, GRAIN), 0.0);
        assert_eq!(get(&p, BLOOM[1]), 0.8);
    }

    /// The title's switch goes off, stays off when the title sets it again, and comes back as
    /// the title last had it.
    #[test]
    fn a_switch_of_the_titles_is_given_back() {
        for own in [0u8, 1] {
            let (mut byte, to_do, kept) = (own, AtomicU32::new(NO_FLARES | GRADE), AtomicU32::new(9));
            // SAFETY: our byte.
            let mut frame = || unsafe {
                hold_off(&raw mut byte, &to_do, NO_FLARES, FLARES_KEPT, &kept);
                byte
            };
            assert_eq!((frame(), frame()), (0, 0));
            assert_eq!(to_do.load(Ordering::Relaxed), NO_FLARES | GRADE | FLARES_KEPT);
            to_do.fetch_and(!NO_FLARES, Ordering::Relaxed);
            assert_eq!(frame(), own);
            assert_eq!(to_do.load(Ordering::Relaxed), GRADE, "nothing of it is left to do");
            assert_eq!(frame(), own);
        }
        let (mut byte, to_do, kept) = (0u8, AtomicU32::new(NO_LOCAL), AtomicU32::new(0));
        // SAFETY: our byte.
        unsafe {
            hold_off(&raw mut byte, &to_do, NO_LOCAL, LOCAL_KEPT, &kept);
            byte = 1;
            hold_off(&raw mut byte, &to_do, NO_LOCAL, LOCAL_KEPT, &kept);
            assert_eq!(byte, 0);
            to_do.fetch_and(!NO_LOCAL, Ordering::Relaxed);
            hold_off(&raw mut byte, &to_do, NO_LOCAL, LOCAL_KEPT, &kept);
        }
        assert_eq!(byte, 1);
    }

    /// The places against the title's own file (read only): `LARP_TITLE_FILE`, build 1.0.2.1.
    #[test]
    #[ignore = "reads the title's file; run with LARP_TITLE_FILE"]
    fn the_places_are_the_builds() {
        use std::io::{Read, Seek, SeekFrom};
        let Some(path) = std::env::var_os("LARP_TITLE_FILE") else { return };
        let mut file = std::fs::File::open(path).unwrap();
        let mut head = vec![0u8; 0x2000];
        file.read_exact(&mut head).unwrap();
        let u32_at = |at: usize| u32::from_le_bytes(head[at..at + 4].try_into().unwrap()) as usize;
        let pe = u32_at(0x3C);
        let sections = pe + 24 + (u32_at(pe + 20) & 0xFFFF);
        let mut read = |rva: usize, n: usize| {
            let (start, raw) = (0..u32_at(pe + 4) >> 16)
                .map(|i| sections + 40 * i)
                .map(|s| (u32_at(s + 12), u32_at(s + 16), u32_at(s + 20)))
                .find(|&(start, size, _)| (start..start + size).contains(&rva))
                .map(|(start, _, raw)| (start, raw))
                .expect("in the file");
            let mut bytes = vec![0u8; n];
            file.seek(SeekFrom::Start((raw + rva - start) as u64)).unwrap();
            file.read_exact(&mut bytes).unwrap();
            bytes
        };
        for (site, target) in [WEATHER_CALL, GRADE_CALL, PACKET_CALL, TABLE_CALL, TABLE_DONE] {
            assert!(callhook::is_call_to(&read(site, 5), site, target), "{site:#x}");
        }
        assert_eq!(read(0x00F5_1CB0, 9), [0x56, 0x57, 0x48, 0x81, 0xEC, 0xF8, 0, 0, 0]);
        // Where each target begins, and the sizes the grading call copies.
        assert_eq!(read(WEATHER_CALL.1, 8), [0xC5, 0xFA, 0x10, 0x05, 0xA0, 0x2C, 0x9F, 0x03]);
        assert_eq!(read(PACKET_CALL.1, 8), [0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54]);
        // Returns at once while the title's film curve is off, else goes on right behind.
        assert_eq!(read(TABLE_CALL.1, 13), [0x80, 0x3D, 0x61, 0x91, 0xB7, 0x06, 0x01, 0x0F, 0x84, 0x03, 0, 0, 0]);
        // The two kinds of screen it has a block for here (60 bytes each): gamma 2.4 and linear.
        let mut mode = |block: usize| u32::from_le_bytes(read(0x062F_ECC0 + 0x3C * block + 0x24, 4).try_into().unwrap());
        assert_eq!([mode(0), mode(2)].map(table_for), [Some(Holds::Screen), Some(Holds::Light)]);
        let grade = read(GRADE_CALL.1, 0xE0);
        assert_eq!(grade[..7], [0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20]);
        let copies = |size: u32| grade.windows(6).filter(|w| w[..2] == [0x41, 0xB8] && w[2..] == size.to_le_bytes()).count();
        assert_eq!((copies(size_of::<Tones>() as u32), copies(size_of::<Balance>() as u32)), (2, 1));
    }
}
