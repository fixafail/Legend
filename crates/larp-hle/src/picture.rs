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
/// In the same block: the gamma an ordinary screen's table is written with (2.4, or as set).
const TABLE_GAMMA: usize = 0x124;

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
/// The two textures local exposure works in (pointers): the title sets its switch to one where it
/// makes both, and only there.
const LOCAL_TEXTURES: [usize; 2] = [0x07B9_5850, 0x07B9_5858];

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
/// Where that mode was read: it is given back to no other manager.
static DOF_OF: AtomicUsize = AtomicUsize::new(0);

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
    // (The menu and the thread that reads a look both come here: the last one is to see all.)
    static ONE: Mutex<()> = Mutex::new(());
    let _one = ONE.lock().unwrap_or_else(|e| e.into_inner());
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

/// Of the dark, middle or bright parts, as far as [`put_tones`] lets them go.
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
const GAMMA: usize = 7;
const GAIN: usize = 11;
const SATURATION: usize = 15;
const CONTRAST: usize = 19;
const PIVOT: usize = 20;
/// The borders, after the groups.
const ENDS: usize = 96;
const TONES_ON: usize = 100;
/// Where shadows end and highlights begin when the title's own block is off (scene light;
/// middle grey is 0.18): 1 stop below it, 1 and 3 above, as the title's second block has them
/// from the start.
const BORDERS: [f32; 3] = [0.09, 0.36, 1.44];

/// Its white balance, 0x88 bytes: whether it is on, then the part for the whole picture (a
/// temperature, a tint, the temperature that is neutral and how much of both is measured
/// anew from the picture), then the same three numbers for each of shadows, midtones and
/// highlights, the borders between those, and whether that second part is on.
type Balance = [u32; 34];
const BALANCE_ON: usize = 2;
const WHOLE: usize = 3;
const ZONES: [usize; 3] = [13, 16, 19];
const ZONE_ENDS: usize = 22;
const ZONES_ON: usize = 26;
const NEUTRAL_KELVIN: f32 = 6500.0;
/// What changes nothing, for the whole picture and for a zone.
const NEUTRAL: [u32; 3] = [NEUTRAL_KELVIN.to_bits(), 0, NEUTRAL_KELVIN.to_bits()];
/// The borders the title's block starts with.
const ZONE_BORDERS: [f32; 4] = [0.25, 0.4, 0.6, 0.75];
/// What the title itself lets the temperature be.
const KELVINS: [f32; 2] = [2_500.0, 40_000.0];

/// The block that changes nothing.
fn neutral_tones() -> Tones {
    let mut tones = [0; 101];
    for group in 0..4 {
        for i in 4..20 {
            tones[group * GROUP + i] = 1.0f32.to_bits();
        }
        tones[group * GROUP + PIVOT] = 0.18f32.to_bits();
    }
    for (i, border) in BORDERS.iter().enumerate() {
        tones[ENDS + i] = border.to_bits();
    }
    tones
}

/// The scene light of the steps a block is followed along: those of the title's own table (33
/// over 14 stops) that a picture's tones lie in, and between each two another.
const STEPS: usize = 61;

fn step_light(step: usize) -> f32 {
    0.18 * ((step as f32 / 64.0 - 0.418_38) * 14.0).exp2()
}

/// Per step, per colour, per zone: see [`parts_of`].
type Parts = [[[f32; 3]; 3]; STEPS];

/// What a block makes of grey of those steps: for each, what its shadows, midtones and
/// highlights give it, in each of red, green and blue. (The title's own formula, compared with
/// its shader for blocks of random numbers: within 0.002 %.)
fn parts_of(tones: &Tones) -> Box<Parts> {
    let f = |at: usize| f32::from_bits(tones[at]);
    // A number of the group for all tones and the zone's, for one colour and for all of them.
    let of = |group: usize, all: usize, colour: usize| [f(all - 3 + colour), f(all), f(group * GROUP + all - 3 + colour), f(group * GROUP + all)];
    let times = |n: [f32; 4]| n.iter().product::<f32>();
    let smooth = |from: f32, to: f32, v: f32| {
        let t = ((v - from) / (to - from)).clamp(0.0, 1.0);
        t * t * (3.0 - 2.0 * t)
    };
    let mut parts = Box::new([[[0.0; 3]; 3]; STEPS]);
    for (step, colours) in parts.iter_mut().enumerate() {
        let light = step_light(step);
        let dark = 1.0 - smooth(0.0, f(ENDS), light);
        let bright = smooth(f(ENDS + 1), f(ENDS + 2), light);
        for (colour, zones) in colours.iter_mut().enumerate() {
            for (zone, (part, weight)) in zones.iter_mut().zip([dark, 1.0 - dark - bright, bright]).enumerate() {
                let group = zone + 1;
                let pivot = f(group * GROUP + PIVOT);
                let contrasted = pivot * (light / pivot).powf(times(of(group, CONTRAST, colour)));
                let raised = contrasted + of(group, OFFSET, colour).iter().sum::<f32>();
                *part = weight * raised.max(0.0).powf(1.0 / times(of(group, GAMMA, colour))) * times(of(group, GAIN, colour));
            }
        }
    }
    parts
}

/// Whether no tone of `parts`, its zones taken `gains` times, comes out darker than one below
/// it, and each that rose `before` keeps half of that, up to `least`. Where the tones fell
/// before (that is the title's own picture), they fall no further.
fn in_order(parts: &Parts, gains: [f32; 3], before: &Parts, least: f32) -> bool {
    let shown = |of: &Parts, step: usize, colour: usize, gains: [f32; 3]| of[step][colour].iter().zip(gains).map(|(p, g)| p * g).sum::<f32>();
    (1..STEPS).all(|step| {
        (0..3).all(|colour| {
            let [below, above] = [step - 1, step].map(|s| shown(parts, s, colour, gains));
            let [below0, above0] = [step - 1, step].map(|s| shown(before, s, colour, [1.0; 3]));
            let rise = if below0 > 0.0 { above0 / below0 - 1.0 } else { 0.0 };
            // (The last bits of two numbers worked out on different ways differ.)
            above >= below * (1.0 + if rise > 0.0 { (rise / 2.0).min(least) } else { rise - 1e-5 })
        })
    })
}

/// The most of a change, up to 1, that `keeps` the tones' order.
fn share(keeps: impl Fn(f32) -> bool) -> f32 {
    if keeps(1.0) {
        return 1.0;
    }
    let (mut takes, mut not) = (0.0, 1.0);
    for _ in 0..7 {
        let half = (takes + not) / 2.0;
        *(if keeps(half) { &mut takes } else { &mut not }) = half;
    }
    takes
}

/// From one of those steps to the next (0.22 stops) a tone stays at least this much brighter
/// with the zones changed, if it was twice that.
const LEAST_RISE: f32 = 0.01;

/// The changes of the tones put on the title's block, as far as brighter stays brighter. Tones
/// turn over where neighbours go opposite ways by more than lies between them: in a bright sky
/// with flat contrast and the zones pulled apart, or in the dark once it is lifted.
fn put_tones(tones: &mut Tones, lift: f32, contrast: f32, evs: [f32; 3]) {
    let own = *tones;
    let flat = |share: f32| {
        let mut t = own;
        with(&mut t[OFFSET], |v| v + lift * share);
        with(&mut t[CONTRAST], |v| v * (1.0 + (contrast - 1.0) * share));
        t
    };
    // (Steeper ones cannot.)
    if lift > 0.0 || contrast < 1.0 {
        let before = parts_of(&own);
        *tones = flat(share(|share| in_order(&parts_of(&flat(share)), [1.0; 3], &before, 0.0)));
    } else {
        *tones = flat(1.0);
    }
    if evs != [0.0; 3] {
        let parts = parts_of(tones);
        let share = share(|share| in_order(&parts, evs.map(|ev| (ev * share).exp2()), &parts, LEAST_RISE));
        for (group, ev) in evs.into_iter().enumerate() {
            with(&mut tones[(group + 1) * GROUP + GAIN], |v| v * (ev * share).exp2());
        }
    }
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
    let changes = (lift(of(Brightness)), times(of(Contrast)), [Shadows, Midtones, Highlights].map(|knob| zone_ev(of(knob))));
    if changes != (0.0, 1.0, [0.0; 3]) {
        // (The title's block is the same for many frames: what was worked out for it stands.)
        thread_local! {
            static LAST: std::cell::Cell<Option<(Tones, (f32, f32, [f32; 3]), Tones)>> = const { std::cell::Cell::new(None) };
        }
        let own = *tones;
        match LAST.get().filter(|l| (l.0, l.1) == (own, changes)) {
            Some((.., then)) => *tones = then,
            None => {
                put_tones(tones, changes.0, changes.1, changes.2);
                LAST.set(Some((own, changes, *tones)));
            }
        }
    }
    with(&mut tones[SATURATION], |v| v * times(of(Saturation)));
    tones[TONES_ON] = tones[TONES_ON] & !0xFF | 1;
    true
}

/// Temperature and tint, put on all three zones alike: in the running game the title measures
/// the numbers for the whole picture itself, and what stands there counts for nothing.
fn grade_balance(balance: &mut Balance, of: impl Fn(Knob) -> i32) -> bool {
    let (warmer, tinted) = (kelvin(of(Knob::Temperature)), tint(of(Knob::Tint)));
    if warmer == 0.0 && tinted == 0.0 {
        return false;
    }
    if balance[BALANCE_ON] == 0 {
        balance[BALANCE_ON..].fill(0);
        balance[WHOLE..][..3].copy_from_slice(&NEUTRAL);
        balance[BALANCE_ON] = 1;
    }
    if balance[ZONES_ON] == 0 {
        ZONES.iter().for_each(|&zone| balance[zone..][..3].copy_from_slice(&NEUTRAL));
        balance[ZONE_ENDS..][..4].copy_from_slice(&ZONE_BORDERS.map(f32::to_bits));
        balance[ZONES_ON] = 1;
    }
    for zone in ZONES {
        if warmer != 0.0 {
            // (Within the title's own range, or where it is already outside of it.)
            with(&mut balance[zone], |v| (v + warmer).clamp(KELVINS[0].min(v), KELVINS[1].max(v)));
        }
        with(&mut balance[zone + 1], |v| v + tinted);
    }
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
/// (`kept`) and given back afterwards, as soon as what the effect needs is `there`.
///
/// # Safety
/// `at` is the title's byte.
unsafe fn hold_off(at: *mut u8, to_do: &AtomicU32, off: u32, kept: u32, own: &AtomicU32, there: impl Fn() -> bool) {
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
        } else if work & kept != 0 && (now != 0 || there()) {
            // (Unless the title has set it itself.)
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
        // (The title writes nothing but a one to the first.)
        hold_off((base + LENS_FLARES) as *mut u8, &WORK, NO_FLARES, FLARES_KEPT, &FLARES, || true);
        // (While its textures are made anew, for another output size, the second waits.)
        let there = || LOCAL_TEXTURES.iter().all(|at| ((base + at) as *const usize).read_volatile() != 0);
        hold_off((base + LOCAL_EXPOSURE) as *mut u8, &WORK, NO_LOCAL, LOCAL_KEPT, &LOCAL, there);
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
        let Some(mode) = crate::benchflight::depth_of_field_mode(base) else {
            // (The title took its manager away, and what was kept of it counts no longer.)
            WORK.fetch_and(!DOF_KEPT, Ordering::Relaxed);
            return;
        };
        let now = mode.read_unaligned();
        if work & NO_DOF != 0 {
            if now != 0 {
                DOF_MODE.store(now, Ordering::Relaxed);
                DOF_OF.store(mode as usize, Ordering::Relaxed);
                WORK.fetch_or(DOF_KEPT, Ordering::Relaxed);
            }
            crate::benchflight::disable_depth_of_field(base, frame);
        } else {
            if now == 0 && work & DOF_KEPT != 0 && DOF_OF.load(Ordering::Relaxed) == mode as usize {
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
fn table_for(mode: u32, gamma: f32) -> Option<Holds> {
    match mode {
        // Rec.709 with the gamma of its settings, and linear light in Rec.709 for HDR10: the two
        // it uses here.
        0 => Some(Holds::Screen { gamma }),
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
    let [mode, gamma] = unsafe { [TABLE_FOR, TABLE_GAMMA].map(|at| (((*regs).rdx as usize + at) as *const u32).read_unaligned()) };
    if let Some(holds) = table_for(mode, f32::from_bits(gamma)) {
        larp_gpu::lut::next_is_the_table(holds);
    }
}

/// After it, before the title's next call.
unsafe extern "C" fn after_table(_regs: *mut Regs) {
    // (Always: the look may have gone off since `before_table`.)
    larp_gpu::lut::table_done();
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
    // Legend[FAC] (FiXaFAiL): leave only the DOF control unavailable when VIrage owns the camera.
    if !crate::benchflight::virage_owns_camera() {
        let camera = if crate::benchflight::frame_hooked() {
            // The benchmark already calls `camera_frame` itself.
            Ok(())
        } else {
            // SAFETY: the caller's promise; the prologue is compared first.
            unsafe { crate::benchflight::hook_camera_frame(base, before_camera_frame) }
        };
        place(NO_DOF, "the camera's frame", camera);
    }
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
            Knob::Brightness => 20,
            Knob::Contrast => 25,
            Knob::Saturation => 30,
            Knob::Shadows => 100,
            Knob::Highlights => -100,
            _ => 0,
        };
        // The title's block is off: on top of the one that changes nothing.
        let mut t = some_tones(0);
        assert!(grade_tones(&mut t, of));
        near(f(t[OFFSET]), 0.01);
        near(f(t[CONTRAST]), 1.25);
        near(f(t[SATURATION]), 1.3);
        near(f(t[GROUP + GAIN]), 0.6f32.exp2());
        near(f(t[2 * GROUP + GAIN]), 1.0);
        near(f(t[3 * GROUP + GAIN]), (-0.6f32).exp2());
        assert_eq!([f(t[ENDS]), f(t[ENDS + 1]), f(t[ENDS + 2])], BORDERS);
        assert_eq!(t[TONES_ON] & 0xFF, 1);
        // It is on: its numbers, changed, and everything else as it was. (Near the neutral one:
        // what the three zones may do hangs on the block.)
        let mut own = some_tones(1);
        for (own, neutral) in own.iter_mut().zip(neutral_tones()).take(TONES_ON) {
            *own = (f(neutral) + f(*own) * 0.01).to_bits();
        }
        let mut t = own;
        assert!(grade_tones(&mut t, of));
        near(f(t[OFFSET]), f(own[OFFSET]) + 0.01);
        near(f(t[CONTRAST]), f(own[CONTRAST]) * 1.25);
        let changed: Vec<usize> = (0..101).filter(|&i| t[i] != own[i]).collect();
        assert_eq!(changed, [OFFSET, SATURATION, CONTRAST, GROUP + GAIN, 3 * GROUP + GAIN]);
    }

    /// What a block makes of the table's steps, and the steps where a tone turns over.
    fn turned_over(tones: &Tones) -> Vec<usize> {
        let shown: Vec<[f32; 3]> = parts_of(tones).iter().map(|colours| colours.map(|zones| zones.iter().sum())).collect();
        (1..STEPS).filter(|&i| (0..3).any(|c| shown[i][c] < shown[i - 1][c])).collect()
    }

    /// No mix of the controls makes a tone darker than one below it, on the neutral block and on
    /// one of the title's; a mix that cannot do so is left alone.
    #[test]
    fn no_mix_turns_tones_over() {
        let mut own = neutral_tones();
        own[TONES_ON] = 1;
        for (at, v) in [(0, 0.004f32), (GAMMA - 2, 0.9), (GAIN - 1, 1.2), (CONTRAST, 1.15), (GROUP + GAIN, 1.2), (2 * GROUP + CONTRAST - 1, 0.9), (3 * GROUP + GAIN, 0.8)] {
            own[at] = v.to_bits();
        }
        assert!(turned_over(&own).is_empty());
        let mut held_back = 0;
        for block in [neutral_tones(), own] {
            for (contrast, brightness) in (0..25).map(|n| (n / 5 * 25 - 50, n % 5 * 50 - 100)) {
                for mix in 0..125 {
                    let [shadows, midtones, highlights] = [mix / 25, mix / 5 % 5, mix % 5].map(|n| n * 50 - 100);
                    let of = |k| match k {
                        Knob::Contrast => contrast,
                        Knob::Brightness => brightness,
                        Knob::Shadows => shadows,
                        Knob::Midtones => midtones,
                        Knob::Highlights => highlights,
                        _ => 0,
                    };
                    let mut t = block;
                    grade_tones(&mut t, of);
                    assert_eq!(turned_over(&t), [0usize; 0], "contrast {contrast}, brightness {brightness}, {shadows} {midtones} {highlights}");
                    let mut plain = block;
                    grade_tones(&mut plain, |k| match k {
                        Knob::Contrast => contrast,
                        Knob::Brightness => brightness,
                        _ => 0,
                    });
                    let shadows_ev = (f(t[GROUP + GAIN]) / f(plain[GROUP + GAIN])).log2();
                    held_back += usize::from(shadows != 0 && (shadows_ev - zone_ev(shadows)).abs() > 1e-4);
                }
            }
        }
        // (Most mixes do all they say.)
        println!("{held_back} of {} mixes held back", 2 * 25 * 125);
        assert!((1..2 * 25 * 125 / 2).contains(&held_back), "{held_back}");
        // The same three by hand, as the title's own shader gives them.
        let mut t = neutral_tones();
        with(&mut t[CONTRAST], |v| v * 0.5);
        with(&mut t[2 * GROUP + GAIN], |v| v * 0.6f32.exp2());
        with(&mut t[3 * GROUP + GAIN], |v| v * (-0.6f32).exp2());
        let shown = |step: usize| parts_of(&t)[step][1].iter().sum::<f32>();
        for (node, by_the_shader) in [(18, 0.4654), (19, 0.4161), (20, 0.3346)] {
            assert!((shown(2 * node) - by_the_shader).abs() < 3e-3, "{node}: {}", shown(2 * node));
        }
        assert!(!turned_over(&t).is_empty());
    }

    /// The block as it stands in the running game (read there by night at the bridge): the title
    /// measures temperature and tint itself, with a weight of 1.
    fn a_measured_balance() -> Balance {
        let mut b: Balance = [0; 34];
        let k = NEUTRAL_KELVIN;
        for (at, v) in [(3, k), (5, 5707.0), (7, 1.0), (8, 1.0), (9, 2500.0), (10, 130_900.0), (11, 9227.0)] {
            b[at] = f32::to_bits(v);
        }
        for (at, v) in [(13, k), (15, k), (16, k), (18, k), (19, k), (21, k), (22, 0.1498), (23, 0.25), (24, 0.6982), (25, 0.7983)] {
            b[at] = f32::to_bits(v);
        }
        for (at, v) in [(27, 0.02931), (28, 0.6), (29, 0.3), (31, 0.3)] {
            b[at] = f32::to_bits(v);
        }
        for on in [BALANCE_ON, 6, 30] {
            b[on] = 1;
        }
        b
    }

    #[test]
    fn temperature_and_tint_go_where_the_title_measures_nothing() {
        let of = |warmth: i32, tint: i32| {
            move |k| match k {
                Knob::Temperature => warmth,
                Knob::Tint => tint,
                _ => 0,
            }
        };
        // With that block and a change of the whole picture's numbers (3 and 4) the title's shader
        // gives the very same picture; with the zones at 9500 K grey gets 1.16 times the
        // red and 0.73 times the blue, at 3500 K 0.46 and 2.26, with a tint of 0.5 1.32 and 1.34.
        let own = a_measured_balance();
        let mut b = own;
        assert!(grade_balance(&mut b, of(100, -100)));
        assert_eq!((b[..ZONES[0]].to_vec(), b[ZONES_ON + 1..].to_vec()), (own[..ZONES[0]].to_vec(), own[ZONES_ON + 1..].to_vec()));
        for zone in ZONES {
            assert_eq!([0, 1, 2].map(|i| f(b[zone + i])), [9500.0, -0.5, 6500.0]);
        }
        assert_eq!((b[ZONES_ON], ZONE_BORDERS.map(f32::to_bits).as_slice()), (1, &b[ZONE_ENDS..][..4]));

        // Zones the title uses itself: on top of each, its borders and neutral temperatures as they are.
        let mut own = own;
        own[ZONES_ON] = 1;
        for (zone, kelvin) in ZONES.into_iter().zip([4000.0f32, 5000.0, 9000.0]) {
            own[zone..][..3].copy_from_slice(&[kelvin.to_bits(), 0.25f32.to_bits(), 7000.0f32.to_bits()]);
        }
        let mut b = own;
        assert!(grade_balance(&mut b, of(50, 20)));
        for (zone, kelvin) in ZONES.into_iter().zip([5500.0, 6500.0, 10_500.0]) {
            assert_eq!([0, 1, 2].map(|i| f(b[zone + i])), [kelvin, 0.35, 7000.0]);
        }
        assert_eq!(b[ZONE_ENDS..], own[ZONE_ENDS..]);

        // The title's own off: its whole-picture part is there, but changes nothing.
        let mut b: Balance = [9; 34];
        b[BALANCE_ON] = 0;
        assert!(grade_balance(&mut b, of(-100, 0)));
        assert_eq!((b[0], b[1], b[BALANCE_ON], b[ZONES_ON]), (9, 9, 1, 1), "what is before it stays");
        assert_eq!(b[WHOLE..][..3], NEUTRAL);
        assert!(b[6..ZONES[0]].iter().chain(&b[ZONES_ON + 1..]).all(|&v| v == 0));
        assert!(ZONES.iter().all(|&zone| f(b[zone]) == 3500.0));

        // The title's own temperature stays with only the tint changed, and within its range.
        let mut b = own;
        for (kelvin, steps, then) in [(20_000.0f32, 0, 20_000.0f32), (40_000.0, 100, 40_000.0), (2_500.0, -100, 2_500.0), (1_900.0, -1, 1_900.0), (5_000.0, -50, 3_500.0)] {
            b[ZONES[1]] = kelvin.to_bits();
            assert!(grade_balance(&mut b, of(steps, 1)));
            assert_eq!(f(b[ZONES[1]]), then, "{kelvin} {steps}");
        }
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
                hold_off(&raw mut byte, &to_do, NO_FLARES, FLARES_KEPT, &kept, || true);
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
            let frame = |byte: &mut u8, there: bool| hold_off(&raw mut *byte, &to_do, NO_LOCAL, LOCAL_KEPT, &kept, || there);
            frame(&mut byte, true);
            byte = 1;
            frame(&mut byte, true);
            assert_eq!(byte, 0);
            to_do.fetch_and(!NO_LOCAL, Ordering::Relaxed);
            frame(&mut byte, true);
            assert_eq!(byte, 1);
            assert_eq!(to_do.load(Ordering::Relaxed), 0);
            // Its textures are gone meanwhile: the 0 stays, and the one comes back with them,
            // whether from here or from the title.
            for by_the_title in [false, true] {
                to_do.fetch_or(NO_LOCAL, Ordering::Relaxed);
                frame(&mut byte, true);
                to_do.fetch_and(!NO_LOCAL, Ordering::Relaxed);
                frame(&mut byte, false);
                assert_eq!((byte, to_do.load(Ordering::Relaxed)), (0, LOCAL_KEPT));
                // (Off and on again while it waits.)
                to_do.fetch_or(NO_LOCAL, Ordering::Relaxed);
                frame(&mut byte, false);
                to_do.fetch_and(!NO_LOCAL, Ordering::Relaxed);
                if by_the_title {
                    byte = 1;
                }
                frame(&mut byte, !by_the_title);
                assert_eq!((byte, to_do.load(Ordering::Relaxed)), (1, 0), "{by_the_title}");
            }
        }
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
        assert_eq!([mode(0), mode(2)].map(|m| table_for(m, 2.4)), [Some(Holds::Screen { gamma: 2.4 }), Some(Holds::Light)]);
        // Local exposure's switch is set from its two textures (`cmp qword [rip + n], 0` twice,
        // then `mov byte [rip + n], bl`).
        let mut named = |at: usize, code: &[u8], long: usize| {
            let bytes = read(at, long);
            assert_eq!(&bytes[..code.len()], code, "{at:#x}");
            (at + long).wrapping_add_signed(i32::from_le_bytes(bytes[code.len()..code.len() + 4].try_into().unwrap()) as isize)
        };
        assert_eq!([0x05A5_88C2, 0x05A5_88CD].map(|at| named(at, &[0x48, 0x83, 0x3D], 8)), LOCAL_TEXTURES);
        assert_eq!(named(0x05A5_88DA, &[0x88, 0x1D], 6), LOCAL_EXPOSURE);
        let grade = read(GRADE_CALL.1, 0xE0);
        assert_eq!(grade[..7], [0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20]);
        let copies = |size: u32| grade.windows(6).filter(|w| w[..2] == [0x41, 0xB8] && w[2..] == size.to_le_bytes()).count();
        assert_eq!((copies(size_of::<Tones>() as u32), copies(size_of::<Balance>() as u32)), (2, 1));
    }
}
