//! The performance panels, painted: the frame's side only notes the frame's time ([`frame`]); a
//! thread of its own gathers the figures and paints the panel twice a second (GDI, Windows' own
//! fonts) into a picture the overlay blends over the output on the card. The first form of this
//! was the author's own, ported from his panels for VIctory and Darner; the panels, their figures
//! and their looks are Legend[FAC]'s (`painted/*`).

pub mod canvas;
mod dashboard;
mod figures;
pub mod glass;
mod small;

use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::thread::Thread;
use std::time::Duration;

use super::Painted;
use super::perf::{self, Size};

/// How often the panel is painted anew.
const EVERY: Duration = Duration::from_millis(500);
/// Before the first picture of a showing: a rate over a few milliseconds is not one.
const FIRST: Duration = Duration::from_millis(120);

/// The output's size the panel was last asked for, as `width << 32 | height` (0: not yet).
static OUTPUT: AtomicU64 = AtomicU64::new(0);

/// Whether the painting thread runs.
static PAINTING: AtomicBool = AtomicBool::new(false);
/// The painting thread, to be woken when the size changes. Its lock is held while the size
/// changes and while a picture is shown: what is painted for the size left is not shown after.
static PAINTER: Mutex<Option<Thread>> = Mutex::new(None);

pub(super) fn lock() -> MutexGuard<'static, Option<Thread>> {
    PAINTER.lock().unwrap_or_else(|e| e.into_inner())
}

/// One of the title's frames reached the host's present while a panel shows, in the `session`th
/// showing: its time is noted, and the painting thread started if it does not run.
pub(super) fn frame(session: u32) {
    figures::note(session);
    if !PAINTING.load(Ordering::Relaxed) && !PAINTING.swap(true, Ordering::AcqRel) {
        let started = std::thread::Builder::new().name("larp-perf-panel".into()).spawn(paint_loop);
        if let Err(e) = started {
            // (The flag stays: the panel is not tried again at every frame.)
            tracing::warn!(error = %e, "performance panel: no thread to paint it");
        }
    }
}

/// Reference units to pixels for a screen `height` high: the panels are laid out for one of 941.
fn scale(height: u32) -> f32 {
    (height as f32 / 941.0).max(0.5)
}

fn output() -> (u32, u32) {
    match OUTPUT.load(Ordering::Relaxed) {
        0 => (1920, 1080),
        v => ((v >> 32) as u32, v as u32),
    }
}

/// A painted picture: its size and straight-alpha pixels.
type Strip = (u32, u32, Arc<Vec<[u8; 4]>>);

/// Paints until the panel is off.
fn paint_loop() {
    *lock() = Some(std::thread::current());
    let mut reader = figures::Reader::default();
    std::thread::park_timeout(FIRST);
    loop {
        let size = perf::size();
        if size == Size::Off {
            break;
        }
        let figures = reader.read(size != Size::Small);
        let painted_for = output();
        let canvas = paint(size, &figures, &figures::specs(), painted_for.1);
        let strip = (canvas.w, canvas.h, Arc::new(canvas.pixels()));
        {
            let _painter = lock();
            if perf::size() == size {
                super::show_painted_in_corner(shows(strip, painted_for));
            }
        }
        std::thread::park_timeout(EVERY);
    }
    // A frame after this starts the next one.
    PAINTING.store(false, Ordering::Release);
}

fn paint(size: Size, f: &figures::Figures, specs: &figures::Specs, height: u32) -> canvas::Canvas {
    match size {
        Size::Off | Size::Small => small::paint(f, height),
        Size::Compact => dashboard::compact(f, height),
        Size::Dashboard => dashboard::dashboard(f, specs, height),
    }
}

/// A painter for the overlay giving `strip`, if it was painted for that output.
fn shows(strip: Strip, painted_for: (u32, u32)) -> super::Painter {
    Arc::new(move |w, h| {
        OUTPUT.store((u64::from(w) << 32) | u64::from(h), Ordering::Relaxed);
        // (Whether it fits is the overlay's to say, once squeezed as the picture is.)
        ((w, h) == painted_for).then(|| Painted { width: strip.0, height: strip.1, at: None, pixels: strip.2.clone() })
    })
}

#[cfg(test)]
mod tests {
    use super::figures::{Bound, Detail, Figures, Minute, Part, Ram, Specs, Vram};
    use super::*;
    use crate::hostmem::Pool;
    use larp_core::i18n::text as said;

    const GB: u64 = 1 << 30;
    const MB: u64 = 1 << 20;

    /// Figures as a run gives them.
    fn figures(generated: bool, drops: u64) -> Figures {
        // Around 11.5 ms, with a few longer frames.
        let graph: Vec<f32> = (0..690)
            .map(|i| {
                let wave = (i as f32 * 0.13).sin() * 0.5 + (i as f32 * 0.9).sin() * 0.35 + ((i * 7919 % 101) as f32 / 101.0 - 0.5) * 1.3;
                if [210, 480].contains(&i) { 21.5 + wave } else { 11.5 + wave }
            })
            .collect();
        let part = |name, mb, color| Part { name, bytes: mb * MB, color };
        Figures {
            fps: 87.0,
            frame_ms: 11.5,
            minute: Some(Minute { mean: 11.5, low1: 14.1, low01: 21.8, longest: 22.4, p99: 13.6 }),
            screen_fps: generated.then_some(174.0),
            drops,
            misses: 0,
            busy: Some(97.0),
            copied_mb: Some(12.4),
            bound: Some(Bound::Gpu),
            graph,
            detail: Detail {
                vram: Some(Vram {
                    used: 11_674 * MB,
                    budget: 14_900 * MB,
                    card: 16 * GB,
                    parts: vec![
                        part(Pool::Streamed.name(), 4_310, [0xE2, 0x5D, 0x1D]),
                        part(Pool::Textures.name(), 2_870, [0x45, 0xA9, 0xCC]),
                        part(Pool::Geometry.name(), 640, [0x96, 0x57, 0x26]),
                        part(Pool::RayTracing.name(), 910, [0x88, 0x96, 0xDC]),
                        part(Pool::Copies.name(), 1_120, [0xB0, 0x9B, 0x49]),
                        part(Pool::FedHeap.name(), 180, [0x42, 0xA3, 0xEC]),
                        part(Pool::FrameGen.name(), 310, [0x3A, 0x74, 0xE3]),
                        part(said("perf.smaller_pools"), 264, figures::SMALLER),
                        part(said("perf.heaps_free"), 420, [0x8E, 0x96, 0xB0]),
                        part(said("perf.unnamed_vram"), 650, [0x66, 0x6E, 0x8A]),
                    ],
                }),
                ram: Some(Ram { game: 13 * GB, commit: 22 * GB + 512 * MB, used: 35 * GB, total: 64 * GB }),
                cpu: Some([31.0, 38.0]),
                pipelines: [7_155, 0, 0],
                cached: 45_221,
                render: Some((2560, 1440)),
                output: (3840, 2160),
                badges: ["DLSS", "Reflex Boost", "HDR10"].map(str::to_owned).to_vec(),
                uptime_s: 12 * 60 + 41,
            },
        }
    }

    fn specs() -> Specs {
        Specs {
            gpu: "NVIDIA GeForce RTX 5080 · 16 GB · 616.64".into(),
            cpu: "AMD Ryzen 9 7950X3D · 16C/32T · 64 GB RAM".into(),
            console: "Xbox Series X",
            build: "69404f44".into(),
        }
    }

    /// Every panel stays well clear of the picture's middle and bottom, where the title has its
    /// radar and its hints, at every usual output.
    #[test]
    fn the_panels_leave_the_picture_free() {
        for (w, h) in [(1280u32, 720u32), (1920, 1080), (2560, 1440), (3440, 1440), (3840, 2160)] {
            let within = |size, wide: f32, high: f32| {
                let c = paint(size, &figures(true, 0), &specs(), h);
                assert!(c.w as f32 <= w as f32 * wide && c.h as f32 <= h as f32 * high, "{size:?} at {w}x{h}: {}x{}", c.w, c.h);
            };
            within(Size::Small, 0.26, 0.03);
            within(Size::Compact, 0.15, 0.22);
            within(Size::Dashboard, 0.35, 0.29);
        }
    }

    /// In every language, at every size the panels come in, no text runs into another or off its
    /// panel. (In a process of its own: the language is the whole process's.)
    #[test]
    fn no_text_is_on_another() {
        let mut child = std::process::Command::new(std::env::current_exe().unwrap());
        child.args(["--ignored", "--exact", "overlay::painted::tests::no_text_is_on_another_in_any_language", "--nocapture"]);
        let out = child.output().unwrap();
        assert!(out.status.success(), "{}{}", String::from_utf8_lossy(&out.stdout), String::from_utf8_lossy(&out.stderr));
        assert!(String::from_utf8_lossy(&out.stdout).contains("1 passed"), "the test is not called that any more");
    }

    #[test]
    #[ignore = "changes the process's language; run by no_text_is_on_another"]
    fn no_text_is_on_another_in_any_language() {
        let mut wrong = std::collections::BTreeSet::new();
        for (language, _) in larp_core::i18n::languages() {
            larp_core::i18n::set_language(Some(language));
            let mut busy = figures(true, 12);
            busy.misses = 140;
            busy.detail.pipelines = [7_155, 18, 1_240];
            busy.detail.badges.push("RR".to_owned());
            let shown = [
                ("compact", Size::Compact, figures(true, 0)),
                ("compact, busy", Size::Compact, busy.clone()),
                ("dashboard", Size::Dashboard, figures(false, 0)),
                ("dashboard, busy", Size::Dashboard, busy),
            ];
            // (A panel set to 50 % on 1080 lines is one on 540. Letters take whole pixels: it is the
            // small panels where they may not keep to their places.)
            for height in [360u32, 540, 720, 800, 900, 1080, 1260, 1440] {
                for (what, size, f) in &shown {
                    let c = paint(*size, f, &specs(), height);
                    for (i, (a, at)) in c.texts.iter().enumerate() {
                        for (b, other) in &c.texts[i + 1..] {
                            let wide = at[2].min(other[2]) - at[0].max(other[0]);
                            let high = at[3].min(other[3]) - at[1].max(other[1]);
                            if wide > 1.0 && high > 1.5 {
                                wrong.insert(format!("{what} {language} at {height}: {a:?} on {b:?}, {wide:.1} x {high:.1}"));
                            }
                        }
                        if at[0] < 0.0 || at[1] < 0.0 || at[2] > c.w as f32 || at[3] > c.h as f32 {
                            wrong.insert(format!("{what} {language} at {height}: {a:?} leaves its panel"));
                        }
                    }
                }
            }
        }
        assert!(wrong.is_empty(), "{} places:\n{}", wrong.len(), wrong.into_iter().take(80).collect::<Vec<_>>().join("\n"));
    }

    /// The ground lets the scene through: at the default setting no pixel of it is solid, and
    /// with the setting at 0 only the letters, shapes and the edge are left.
    #[test]
    fn the_glass_is_see_through() {
        let c = paint(Size::Dashboard, &figures(false, 0), &specs(), 1440);
        // A spot with nothing on it: between the two columns.
        let at = ((c.h / 2 * c.w + c.w / 2) * 4) as usize;
        let alpha = f32::from(c.px[at + 3]) / 255.0;
        assert!((0.45..0.75).contains(&alpha), "{alpha}");
    }

    /// Before the first second is over, and where the system tells nothing, the panels are
    /// painted all the same.
    #[test]
    fn empty_figures_are_painted() {
        for size in [Size::Small, Size::Compact, Size::Dashboard] {
            let c = paint(size, &Figures::default(), &Specs::default(), 1080);
            assert!(c.w > 0 && c.px.iter().any(|&b| b > 0));
        }
    }

    /// The panels as raw pictures (RGBA, straight alpha) where `LARP_PANEL_PICTURES` says
    /// (nothing is written without it).
    #[test]
    fn pictures() {
        let Some(dir) = std::env::var_os("LARP_PANEL_PICTURES") else { return };
        let dir = std::path::Path::new(&dir);
        for h in [1080u32, 1440, 2160] {
            for (name, size, f) in [
                ("small", Size::Small, figures(false, 0)),
                ("small-fg", Size::Small, figures(true, 0)),
                ("small-drops", Size::Small, figures(false, 3)),
                ("compact", Size::Compact, figures(false, 0)),
                ("compact-fg", Size::Compact, figures(true, 0)),
                ("dashboard", Size::Dashboard, figures(false, 0)),
                ("dashboard-fg", Size::Dashboard, figures(true, 0)),
                ("dashboard-empty", Size::Dashboard, Figures::default()),
            ] {
                let began = std::time::Instant::now();
                let c = paint(size, &f, &specs(), h);
                let px = c.pixels();
                println!("{name} {h}: {}x{}, {:.1} ms", c.w, c.h, began.elapsed().as_secs_f64() * 1000.0);
                let bytes: Vec<u8> = px.into_iter().flatten().collect();
                std::fs::write(dir.join(format!("{name}-{h}-{}x{}.rgba", c.w, c.h)), bytes).expect("written");
            }
        }
    }
}
