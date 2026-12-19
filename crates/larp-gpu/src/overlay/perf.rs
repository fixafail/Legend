//! The performance panel, in a corner of the output. F9 (`larp_hle`'s gameinput) goes through its
//! sizes: small (one line: the rate, the frame time, the 1 % low and the draws left out), compact
//! (one column: these with a graph of the last seconds' frame times, the card's load and memory),
//! the dashboard (two columns: the memory by pool, the processor, the pipelines and what the PC is
//! made of too) and off. Shown from the start with `LARP_PERF_OVERLAY` (`mini`, `compact`, or `1`,
//! `medium` or `full` for the dashboard). While the settings menu is at the left, it stands at the
//! right; under one that takes the whole picture it waits.
//!
//! Hidden, a present reads one atomic here (and, at most every 50 ms, F9: [`poll_key`]). Shown,
//! each of the title's frames at the host's present notes its time, a few plain stores; the
//! figures are gathered and the panel is painted by a thread of its own ([`super::painted`]), from
//! counts kept elsewhere and plain system queries; no lock of the submission path is taken.

use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};

/// The panel's size, in the order F9 goes through them.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Size {
    Off = 0,
    Small = 1,
    Compact = 2,
    Dashboard = 3,
}

/// How many sizes there are, off among them.
const SIZES: u32 = 4;

impl Size {
    pub fn of(n: u32) -> Size {
        match n % SIZES {
            1 => Size::Small,
            2 => Size::Compact,
            3 => Size::Dashboard,
            _ => Size::Off,
        }
    }

    /// The size `LARP_PERF_OVERLAY` asks for.
    fn asked(value: &str) -> Size {
        match value.trim().to_ascii_lowercase().as_str() {
            "" | "0" | "off" => Size::Off,
            "mini" | "small" => Size::Small,
            "compact" => Size::Compact,
            _ => Size::Dashboard,
        }
    }
}

/// Presses of F9 so far (the size is this modulo [`SIZES`], [`Size::of`]), with the environment's start
/// size; [`UNREAD`] until the environment was read.
static TOGGLES: AtomicU32 = AtomicU32::new(UNREAD);
const UNREAD: u32 = u32::MAX;

/// [`TOGGLES`], read from the environment the first time.
fn toggles() -> u32 {
    let t = TOGGLES.load(Ordering::Acquire);
    if t != UNREAD {
        return t;
    }
    let start = Size::asked(&std::env::var("LARP_PERF_OVERLAY").unwrap_or_default());
    let _ = TOGGLES.compare_exchange(UNREAD, start as u32, Ordering::AcqRel, Ordering::Acquire);
    TOGGLES.load(Ordering::Acquire)
}

/// The panel's size now.
pub fn size() -> Size {
    Size::of(toggles())
}

/// Whether F9 is held, as last seen.
static HELD: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

/// F9 seen held or not (by the title's input or by [`poll_key`]): a press shows the next size.
pub fn key(held: bool) {
    if HELD.swap(held, Ordering::AcqRel) != held && held {
        toggle();
    }
}

/// F9 read while the game's window has the focus, at most every [`POLL_EVERY_MS`]: the title does not
/// poll its input at every moment (at the start, while it loads), and a press then was lost. (A
/// press is held for longer than that, and the queries are system calls: not made at each present.)
fn poll_key() {
    static START: std::sync::OnceLock<std::time::Instant> = std::sync::OnceLock::new();
    static LAST: AtomicU64 = AtomicU64::new(0);
    let now = START.get_or_init(std::time::Instant::now).elapsed().as_millis() as u64 + 1;
    let last = LAST.load(Ordering::Relaxed);
    if last != 0 && now - last < POLL_EVERY_MS {
        return;
    }
    LAST.store(now, Ordering::Relaxed);
    use windows::Win32::UI::Input::KeyboardAndMouse::GetAsyncKeyState;
    use windows::Win32::UI::WindowsAndMessaging::{GetForegroundWindow, GetWindowThreadProcessId};
    let mut pid = 0u32;
    // SAFETY: plain queries of the foreground window and the key's state.
    let ours = unsafe {
        let window = GetForegroundWindow();
        !window.is_invalid() && GetWindowThreadProcessId(window, Some(&mut pid)) != 0 && pid == std::process::id()
    };
    if ours {
        // SAFETY: as above.
        key(unsafe { GetAsyncKeyState(0x78) } as u16 & 0x8000 != 0);
    }
}

/// The time between two readings of F9 by [`poll_key`].
const POLL_EVERY_MS: u64 = 50;

/// The next size: small, compact, the dashboard, off, and small again.
pub fn toggle() {
    let t = toggles();
    change(t, t.wrapping_add(1));
}

/// Shows the panel at `size` from now on (the settings menu): as F9 would after enough presses.
pub fn set_size(size: Size) {
    let t = toggles();
    let ahead = (size as u32 + SIZES - t % SIZES) % SIZES;
    if ahead != 0 {
        change(t, t + ahead);
    }
}

/// From `from` presses to `to`, unless another thread changed them since `from` was read.
fn change(from: u32, to: u32) {
    // Under the lock a picture is shown under, so that a panel being painted as it is hidden is
    // not shown after.
    let painter = super::painted::lock();
    if TOGGLES.compare_exchange(from, to, Ordering::AcqRel, Ordering::Acquire).is_err() {
        return;
    }
    if Size::of(to) == Size::Off {
        super::hide_corner();
    }
    // The new size is painted at once, not at the next half second.
    if let Some(thread) = painter.as_ref() {
        thread.unpark();
    }
}

/// Sessions of the panel so far: one more each time it shows after being off, so that its history
/// starts anew then but not from size to size.
fn session(t: u32) -> u32 {
    // Each round of presses is one session; the start size counts as the first round's.
    t / SIZES
}

/// One of the title's frames reached the host's present (on either path).
pub(crate) fn frame() {
    poll_key();
    let t = toggles();
    if Size::of(t) != Size::Off {
        super::painted::frame(session(t));
    }
}

/// Frame generation now: frames shown for each of the title's (0: off), its name, whether it is
/// AMD's (one added to each), and whether Streamline presents the generated frames (our presents
/// then count only the title's).
pub(super) fn generation() -> (u32, &'static str, bool, bool) {
    if crate::slfg::live() {
        let n = crate::slfg::shown_per_frame();
        return if n > 1 { (n, "DLSS", false, true) } else { (0, "", false, true) };
    }
    match crate::dlssfg::running() {
        Some(g) => (
            crate::dlssfg::generated_each() + 1,
            g.name(),
            matches!(g, crate::dlssfg::Generator::Fsr | crate::dlssfg::Generator::Ditto),
            false,
        ),
        None => (0, "", false, false),
    }
}

/// Swap chain presents so far, on either path (the title's frames, and
/// frame generation's own with them).
static PRESENTS: AtomicU64 = AtomicU64::new(0);

/// A swap chain present was made.
pub(crate) fn presented() {
    PRESENTS.fetch_add(1, Ordering::Relaxed);
}

/// The presents so far ([`presented`]).
pub(super) fn presents() -> u64 {
    PRESENTS.load(Ordering::Relaxed)
}

/// The frame line's figures of its last second, as f32 bits (NaN before
/// the first): the card's busy share in percent (NaN too while it is not
/// known), and the megabytes of title memory a frame copied.
static BUSY: AtomicU32 = AtomicU32::new(u32::MAX);
static COPIED: AtomicU32 = AtomicU32::new(u32::MAX);

/// The frame line's figures of the second just counted (`host`'s meter).
pub(crate) fn second(busy_percent: Option<f64>, copied_mb: f64) {
    BUSY.store(
        (busy_percent.unwrap_or(f64::NAN) as f32).to_bits(),
        Ordering::Relaxed,
    );
    COPIED.store((copied_mb as f32).to_bits(), Ordering::Relaxed);
}

/// The figures [`second`] left: the card's busy share in percent and the megabytes a frame copied,
/// each where it is known.
pub(super) fn card_second() -> [Option<f32>; 2] {
    [&BUSY, &COPIED].map(|v| Some(f32::from_bits(v.load(Ordering::Relaxed))).filter(|v| !v.is_nan()))
}

/// Frame times (ms) for the 1% low, 0.1% low, and longest frame. All F9
/// panels use the mean duration of the slowest fraction of title frames.
pub(super) fn frame_lows(times: impl ExactSizeIterator<Item = f32>) -> Option<[f32; 3]> {
    let count = times.len();
    if count < 100 {
        return None;
    }
    let mut samples: Vec<_> = times.collect();
    let one = count.div_ceil(100);
    let tenth = count.div_ceil(1000);
    let descending = |a: &f32, b: &f32| b.total_cmp(a);
    samples.select_nth_unstable_by(one - 1, descending);
    let tail = &mut samples[..one];
    tail.sort_unstable_by(descending);
    Some([tail.iter().sum::<f32>() / one as f32, tail[..tenth].iter().sum::<f32>() / tenth as f32, tail[0]])
}

#[cfg(test)]
#[test]
fn frame_lows_match_the_sorted_tail_across_cutoffs_and_ties() {
    for n in [0usize, 99, 100, 101, 200, 999, 1000, 1001, 3600] {
        let mut times: Vec<_> = (0..n).map(|i| (i * 37 % 53 + 5) as f32).collect();
        let got = frame_lows(times.iter().copied());
        if n < 100 {
            assert_eq!(got, None);
            continue;
        }
        times.sort_by(|a, b| b.total_cmp(a));
        let mean = |k: usize| times[..k].iter().sum::<f32>() / k as f32;
        assert_eq!(got, Some([mean(n.div_ceil(100)), mean(n.div_ceil(1000)), times[0]]));
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn f9_goes_through_the_sizes_and_back_to_off() {
        let round: Vec<Size> = (0..=SIZES).map(Size::of).collect();
        assert_eq!(round, [Size::Off, Size::Small, Size::Compact, Size::Dashboard, Size::Off]);
        // A round is one session, whatever size it began with.
        assert_eq!(session(Size::Small as u32), session(Size::Dashboard as u32));
        assert_ne!(session(Size::Dashboard as u32), session(SIZES + 1));
    }

    #[test]
    fn the_start_variable_names_every_size() {
        for (value, size) in [
            ("", Size::Off),
            ("0", Size::Off),
            ("mini", Size::Small),
            (" Compact ", Size::Compact),
            ("1", Size::Dashboard),
            ("medium", Size::Dashboard),
            ("full", Size::Dashboard),
        ] {
            assert_eq!(Size::asked(value), size, "{value:?}");
        }
    }
}
