// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! The two larger performance panels: the compact one, a single column with
//! what matters most, and the dashboard, two columns with everything. Both
//! are laid out in reference units ([`super::scale`]) on the same glass.

use super::super::panels;
use super::canvas::{Align, Canvas, Face, width};
use super::figures::{Bound, Figures, GRAPH_OVER_MS, Ram, Specs, Vram};
use super::glass::{
    AMBER, Along, CYAN, INPUT_BORDER, LED_ERR, LED_OK, LED_WARN, PANEL_RAISED, Rgb, TEXT_MUTED, TEXT_PRIMARY,
    TEXT_SECONDARY,
};
use super::scale;
use larp_core::i18n::text as said;

/// The brand line: the version is the build's own.
pub(super) const BRAND: &str = concat!("Legend v", env!("CARGO_PKG_VERSION"), " | Fidelity first.");

const PAD: f32 = 12.0;
/// The texts' sizes: the body's, the small labels' and the stat figures'.
const BODY: f32 = 10.2;
const FINE: f32 = 9.0;
const FIGURE: f32 = 13.5;

/// No smaller than this: letters go down to 8 pixels, and the lines' places are made for letters
/// that shrink with them.
const LEAST: f32 = 0.78;

/// The panel being drawn, in reference units.
struct Sheet {
    c: Canvas,
    k: f32,
}

impl Sheet {
    fn new(wide: f32, high: f32, height: u32) -> Sheet {
        let k = (scale(height) * panels::scale()).max(LEAST);
        let mut c = Canvas::new((wide * k).ceil() as u32, (high * k).ceil() as u32);
        c.glass(6.0 * k);
        Sheet { c, k }
    }

    /// A text with its baseline at `y`; its width.
    fn text(&mut self, x: f32, y: f32, size: f32, face: Face, color: Rgb, text: &str) -> f32 {
        let k = self.k;
        self.c.text(x * k, y * k, size * k, face, color, Align::Left, text) / k
    }

    /// One that ends at `x`.
    fn right(&mut self, x: f32, y: f32, size: f32, color: Rgb, text: &str) -> f32 {
        let k = self.k;
        self.c.text(x * k, y * k, size * k, Face::Regular, color, Align::Right, text) / k
    }

    fn width(&self, size: f32, text: &str) -> f32 {
        width(size * self.k, Face::Regular, text) / self.k
    }

    fn rect(&mut self, [x, y, w, h]: [f32; 4], r: f32, color: Rgb, alpha: f32) {
        let k = self.k;
        self.c.rect([x * k, y * k, w * k, h * k], r * k, color, alpha);
    }

    /// A line one pixel high.
    fn hair(&mut self, x: f32, y: f32, w: f32) {
        let k = self.k;
        self.c.rect([x * k, (y * k).round(), w * k, 1.0], 0.0, INPUT_BORDER, 0.8);
    }

    fn meter(&mut self, [x, y, w, h]: [f32; 4], parts: &[(f32, Rgb)], mark: Option<f32>) {
        let k = self.k;
        // (On whole pixels: a thin bar between two rows of them is a blur.)
        let (top, high) = ((y * k).round(), (h * k).round().max(2.0));
        self.c.meter([x * k, top, w * k, high], parts, mark);
    }

    /// The brand line over the fine sunset line; `beside` at its right.
    fn head(&mut self, wide: f32, beside: &str) {
        self.text(PAD, 14.0, FINE, Face::Regular, TEXT_SECONDARY, BRAND);
        self.right(wide - PAD, 14.0, FINE, TEXT_MUTED, beside);
        let k = self.k;
        let (top, high) = ((19.0 * k).round(), (1.3 * k).round().max(2.0));
        self.c.sunset([PAD * k, top, (wide - 2.0 * PAD) * k, high], 0.0, Along::Across);
    }

    /// A pill that ends at `x`; the place its left edge is at.
    fn pill(&mut self, x: f32, y: f32, color: Rgb, text: &str) -> f32 {
        let wide = self.width(FINE, text) + 11.0;
        self.rect([x - wide, y - 9.2, wide, 12.4], 6.2, PANEL_RAISED, 0.9);
        self.rect([x - wide, y - 9.2, wide, 12.4], 6.2, color, 0.16);
        self.right(x - 5.5, y, FINE, color, text);
        x - wide
    }

    /// The rate, large, with what the screen shows while frames are
    /// generated, and at the right the frame time and what holds it back.
    fn rate(&mut self, f: &Figures, x: f32, y: f32, wide: f32) {
        let rate = |fps: f32| if fps > 0.0 { format!("{fps:.0}") } else { "--".to_owned() };
        let mut at = x - 1.0;
        at += self.text(at, y + 25.0, 31.0, Face::Light, TEXT_PRIMARY, &rate(f.fps)) + 5.0;
        match f.screen_fps {
            Some(shown) => {
                at += self.text(at, y + 25.0, 12.0, Face::Regular, TEXT_MUTED, "->") + 4.0;
                at += self.text(at, y + 25.0, 18.0, Face::Light, TEXT_PRIMARY, &rate(shown)) + 4.0;
                self.text(at, y + 25.0, BODY, Face::Regular, CYAN, "FPS FG");
            }
            None => {
                self.text(at, y + 25.0, BODY, Face::Regular, CYAN, "FPS");
            }
        }
        let time = if f.fps > 0.0 { format!("{:.1} ms", f.frame_ms) } else { "-- ms".to_owned() };
        self.right(x + wide, y + 11.5, 15.0, TEXT_PRIMARY, &time);
        if let Some(bound) = f.bound {
            let color = match bound {
                Bound::Gpu => CYAN,
                Bound::Cpu => LED_WARN,
                Bound::Cap => TEXT_SECONDARY,
            };
            self.pill(x + wide, y + 25.5, color, bound.name());
        }
    }

    /// The last seconds' frame times: a line in cyan, what is half as long
    /// again as usual in amber, over lines at the rates everyone knows.
    fn graph(&mut self, f: &Figures, [x, y, w, h]: [f32; 4]) {
        self.rect([x, y, w, h], 3.0, PANEL_RAISED, 0.55);
        let k = self.k;
        let (left, columns) = ((x * k).round() as i32 + 1, ((w * k).round() as usize).saturating_sub(2));
        let times = columns_of(&f.graph, columns);
        let mut sorted: Vec<f32> = f.graph.clone();
        if sorted.is_empty() || columns == 0 {
            return;
        }
        sorted.sort_by(f32::total_cmp);
        let usual = sorted[sorted.len() / 2];
        let top = graph_top(usual, sorted[sorted.len() - 1]);
        let (roof, floor) = ((y + 2.0) * k, (y + h - 1.0) * k);
        let at = |ms: f32| floor - (ms / top).min(1.0) * (floor - roof);
        for (ms, _) in references(top) {
            self.c.dashes((x + 1.0) * k, (w - 2.0) * k, at(ms), TEXT_MUTED, 0.45);
        }
        let slow: Vec<bool> = times.iter().map(|ms| ms.is_some_and(|ms| ms > usual * 1.5 && ms > usual + 3.0)).collect();
        let ys: Vec<Option<f32>> = times.iter().map(|ms| ms.map(at)).collect();
        self.c.trace(left, &ys, (1.1 * k).max(1.2), floor, |i| if slow[i] { AMBER } else { CYAN });
        // Their names over the trace, each on the side of its line away from the frames' usual
        // time, where little of it runs; one without room there, or on another's, is left out.
        let mut last: Option<f32> = None;
        for (ms, name) in references(top) {
            let base = if ms > usual { at(ms) / k - 2.2 } else { at(ms) / k + 8.6 };
            if base - 7.0 < y || base + 1.0 > y + h || last.is_some_and(|l| (l - base).abs() < 10.0) {
                continue;
            }
            last = Some(base);
            let wide = self.width(FINE, name);
            self.rect([x + w - 7.0 - wide, base - 7.6, wide + 5.0, 9.6], 2.0, PANEL_RAISED, 0.72);
            self.right(x + w - 4.0, base, FINE, TEXT_MUTED, name);
        }
    }

    /// A figure over its label.
    fn stat(&mut self, x: f32, y: f32, value: &str, unit: &str, label: &str) {
        let w = self.text(x, y + 11.0, FIGURE, Face::Regular, TEXT_PRIMARY, value);
        self.text(x + w + 2.5, y + 11.0, FINE, Face::Regular, TEXT_MUTED, unit);
        self.text(x, y + 21.5, FINE, Face::Regular, TEXT_MUTED, label);
    }

    /// A label and its value over a meter.
    fn measure(&mut self, [x, y, w]: [f32; 3], label: &str, value: &str, aside: &str, parts: &[(f32, Rgb)], mark: Option<f32>) {
        self.text(x, y + 9.5, BODY, Face::Regular, TEXT_SECONDARY, label);
        let mut end = x + w;
        if !aside.is_empty() {
            end -= self.right(end, y + 9.5, FINE, TEXT_MUTED, aside) + 5.0;
        }
        self.right(end, y + 9.5, BODY, TEXT_PRIMARY, value);
        self.meter([x, y + 13.5, w, 3.0], parts, mark);
    }

    fn line(&mut self, [x, y, w]: [f32; 3], label: &str, value: &str, color: Rgb) -> f32 {
        self.text(x, y, BODY, Face::Regular, TEXT_SECONDARY, label);
        self.right(x + w, y, BODY, color, value)
    }

    /// Draws left out and shaders not in the cache: a green light at 0 / 0.
    fn integrity(&mut self, f: &Figures, at: [f32; 3]) {
        let color = match (f.drops, f.misses) {
            (0, 0) => LED_OK,
            (0, _) => LED_WARN,
            _ => LED_ERR,
        };
        let w = self.line(at, said("perf.integrity"), &format!("{} / {}", f.drops, f.misses), color);
        let k = self.k;
        self.c.led((at[0] + at[2] - w - 8.0) * k, (at[1] - 3.6) * k, 2.4 * k, color);
    }

    fn card(&mut self, f: &Figures, [x, y, w]: [f32; 3], copies: bool) {
        let value = f.busy.map_or_else(|| "--".to_owned(), |b| format!("{b:.0} %"));
        let aside = match f.copied_mb {
            Some(mb) if copies => larp_core::i18n::format("perf.copies", &[&format!("{mb:.1} MB")]),
            _ => String::new(),
        };
        self.measure([x, y, w], "GPU", &value, &aside, &[(f.busy.unwrap_or(0.0) / 100.0, CYAN)], None);
    }

    fn processor(&mut self, f: &Figures, at: [f32; 3]) {
        let [game, all] = f.detail.cpu.unwrap_or([0.0; 2]);
        let percent = |v: f32| if f.detail.cpu.is_some() { format!("{v:.0} %") } else { "--".to_owned() };
        let aside = format!("{} {}", said("perf.system"), percent(all));
        // The game's part of the whole load, and the rest of the system's.
        self.measure(at, "CPU", &percent(game), &aside, &[(game / 100.0, CYAN), ((all - game).max(0.0) / 100.0, TEXT_MUTED)], None);
    }

    fn vram(&mut self, v: &Vram, at: [f32; 3]) {
        let whole = v.card.max(v.budget).max(v.used).max(1) as f32;
        let color = if v.used > v.budget {
            LED_ERR
        } else if v.used as f32 > v.budget as f32 * 0.95 {
            LED_WARN
        } else {
            CYAN
        };
        let value = format!("{} / {}", gb(v.used), gb(v.budget));
        self.measure(at, "VRAM", &format!("{value} GB"), "", &[(v.used as f32 / whole, color)], Some(v.budget as f32 / whole));
    }

    fn ram(&mut self, r: &Ram, at: [f32; 3]) {
        let whole = r.total.max(1) as f32;
        let color = if r.used as f32 > whole * 0.95 { LED_WARN } else { CYAN };
        let aside = format!("Commit {} GB", gb(r.commit));
        // What the game holds of it, then everything else in use.
        let others = r.used.saturating_sub(r.game) as f32 / whole;
        let value = format!("{} / {} GB", gb(r.used), gb(r.total));
        self.measure(at, "RAM", &value, &aside, &[(r.game.min(r.used) as f32 / whole, color), (others, TEXT_MUTED)], None);
    }

    /// A small heading with the sunset at its left.
    fn heading(&mut self, x: f32, y: f32, text: &str) {
        let k = self.k;
        self.c.sunset([(x * k).round(), (y - 7.8) * k, (1.6 * k).round().max(2.0), 8.6 * k], 0.0, Along::Down);
        self.text(x + 6.0, y, BODY, Face::Strong, TEXT_PRIMARY, text);
    }

    /// The card's memory by pool: one bar, its names under it in two columns
    /// of `rows`.
    fn pools(&mut self, v: &Vram, [x, y, w]: [f32; 3], rows: usize) {
        let parts = fold(&v.parts, rows * 2);
        let whole = parts.iter().map(|p| p.1).sum::<u64>().max(1) as f32;
        let shares: Vec<(f32, Rgb)> = parts.iter().map(|p| (p.1 as f32 / whole, p.2)).collect();
        self.meter([x, y, w, 5.0], &shares, None);
        let column = (w - 14.0) / 2.0;
        for (i, (name, bytes, color)) in parts.iter().enumerate() {
            let (cx, cy) = (x + (i / rows) as f32 * (column + 14.0), y + 16.0 + (i % rows) as f32 * 10.8);
            self.rect([cx, cy - 6.0, 5.0, 5.0], 1.2, *color, 1.0);
            let size = self.right(cx + column, cy, FINE, TEXT_SECONDARY, &amount(*bytes));
            let room = column - 8.0 - size - 4.0;
            let name = cut(name, |t| self.width(FINE, t) <= room);
            self.text(cx + 8.0, cy, FINE, Face::Regular, TEXT_MUTED, &name);
        }
    }
}

fn gb(bytes: u64) -> String {
    format!("{:.1}", bytes as f64 / f64::from(1u32 << 30))
}

/// A size in GB with a decimal from 1 GB on, else in MB.
fn amount(bytes: u64) -> String {
    if bytes >= 1 << 30 { format!("{} GB", gb(bytes)) } else { format!("{} MB", bytes >> 20) }
}

/// `text`, shortened with an ellipsis until it `fits`.
fn cut(text: &str, fits: impl Fn(&str) -> bool) -> String {
    if fits(text) {
        return text.to_owned();
    }
    let mut chars: Vec<char> = text.chars().collect();
    while chars.pop().is_some() {
        let shorter = format!("{}…", chars.iter().collect::<String>().trim_end());
        if fits(&shorter) {
            return shorter;
        }
    }
    String::new()
}

/// At most `most` parts: the smallest ones past that go together into the
/// one the smaller pools are in (or take its place).
fn fold(parts: &[super::figures::Part], most: usize) -> Vec<(&'static str, u64, Rgb)> {
    let mut parts: Vec<(&'static str, u64, Rgb)> = parts.iter().map(|p| (p.name, p.bytes, p.color)).collect();
    let others = said("perf.smaller_pools");
    while parts.len() > most {
        let least = |keep: Option<usize>| {
            (0..parts.len()).filter(|&i| Some(i) != keep).min_by_key(|&i| parts[i].1).unwrap_or(0)
        };
        let into = parts.iter().position(|p| p.0 == others).unwrap_or_else(|| least(None));
        let from = least(Some(into));
        let more = parts[from].1;
        parts[into] = (others, parts[into].1 + more, super::figures::SMALLER);
        parts.remove(from);
    }
    parts
}

/// The rates worth a line in a graph up to `top` milliseconds, at most two:
/// those nearest its top.
fn references(top: f32) -> Vec<(f32, &'static str)> {
    const RATES: [(f32, &str); 6] = [
        (1000.0 / 15.0, "66.7 ms | 15 FPS"),
        (1000.0 / 30.0, "33.3 ms | 30 FPS"),
        (1000.0 / 60.0, "16.7 ms | 60 FPS"),
        (1000.0 / 120.0, "8.3 ms | 120 FPS"),
        (1000.0 / 240.0, "4.2 ms | 240 FPS"),
        (1000.0 / 480.0, "2.1 ms | 480 FPS"),
    ];
    RATES.into_iter().filter(|r| r.0 < top * 0.97 && r.0 > top * 0.2).take(2).collect()
}

/// The graph's top in milliseconds: twice the usual time, more for a longer
/// frame, though not past four times (a hitch then touches the top, and the
/// usual frames keep their shape).
fn graph_top(usual: f32, longest: f32) -> f32 {
    (longest * 1.12).clamp(usual * 2.0, (usual * 4.0).max(0.001)).max(1.0)
}

/// The frames' `times` (oldest first) as the longest one in each of
/// `columns` equal parts of the graph's time, the newest at the right: no
/// long frame is lost between two columns. None where there is no frame yet.
fn columns_of(times: &[f32], columns: usize) -> Vec<Option<f32>> {
    let mut out: Vec<Option<f32>> = vec![None; columns];
    let each = GRAPH_OVER_MS / columns.max(1) as f32;
    let mut end = 0.0f32;
    for &ms in times.iter().rev() {
        let (from, to) = ((end / each) as usize, ((end + ms) / each) as usize);
        for back in from..=to.max(from) {
            if let Some(slot) = columns.checked_sub(back + 1).and_then(|i| out.get_mut(i)) {
                *slot = Some(slot.map_or(ms, |have| have.max(ms)));
            }
        }
        end += ms;
    }
    out
}

/// `s` seconds as hours, minutes and seconds.
fn lasted(s: u64) -> String {
    format!("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60)
}

/// The rate a frame time makes, or dashes.
fn rate_of(ms: Option<f32>) -> String {
    ms.filter(|&ms| ms > 0.0).map_or_else(|| "--".to_owned(), |ms| format!("{:.0}", 1000.0 / ms))
}

fn time_of(ms: Option<f32>) -> String {
    ms.map_or_else(|| "--".to_owned(), |ms| if ms < 99.95 { format!("{ms:.1}") } else { format!("{ms:.0}") })
}

/// The compact panel: one column.
pub(super) fn compact(f: &Figures, height: u32) -> Canvas {
    const WIDE: f32 = 236.0;
    let inner = WIDE - 2.0 * PAD;
    let mut s = Sheet::new(WIDE, 198.0, height);
    s.head(WIDE, "");
    s.rate(f, PAD, 27.0, inner);
    s.graph(f, [PAD, 61.0, inner, 34.0]);
    let third = inner / 3.0;
    s.stat(PAD, 99.0, &rate_of(f.minute.map(|m| m.low1)), "FPS", said("perf.1pct_low"));
    s.stat(PAD + third, 99.0, &rate_of(f.minute.map(|m| m.low01)), "FPS", said("perf.01pct_low"));
    s.stat(PAD + 2.0 * third, 99.0, &time_of(f.minute.map(|m| m.longest)), "ms", said("perf.longest"));
    s.card(f, [PAD, 126.0, inner], false);
    if let Some(v) = &f.detail.vram {
        s.vram(v, [PAD, 147.0, inner]);
    }
    s.hair(PAD, 172.0, inner);
    s.integrity(f, [PAD, 186.5, inner]);
    s.c
}

/// The dashboard: two columns.
pub(super) fn dashboard(f: &Figures, specs: &Specs, height: u32) -> Canvas {
    const WIDE: f32 = 560.0;
    const GUTTER: f32 = 22.0;
    const ROWS: usize = 5;
    let column = (WIDE - 2.0 * PAD - GUTTER) / 2.0;
    let mut s = Sheet::new(WIDE, 262.0, height);
    s.head(WIDE, specs.console);

    // What the PC is and what is on.
    s.text(PAD, 34.5, FINE, Face::Regular, TEXT_SECONDARY, &specs.gpu);
    s.text(PAD, 46.5, FINE, Face::Regular, TEXT_SECONDARY, &specs.cpu);
    let (w, h) = f.detail.output;
    let size = match f.detail.render {
        Some((rw, rh)) => format!("{rw}x{rh} -> {w}x{h}"),
        None => format!("{w}x{h}"),
    };
    s.right(WIDE - PAD, 34.5, FINE, TEXT_SECONDARY, &size);
    let mut end = WIDE - PAD;
    for badge in f.detail.badges.iter().rev() {
        end = s.pill(end, 47.5, CYAN, badge) - 4.0;
    }
    s.hair(PAD, 54.0, WIDE - 2.0 * PAD);

    // Left: the frames, and how busy the PC is with them.
    let x = PAD;
    s.rate(f, x, 60.0, column);
    s.graph(f, [x, 94.0, column, 46.0]);
    let third = column / 3.0;
    let m = f.minute;
    s.stat(x, 144.0, &time_of(m.map(|m| m.mean)), "ms", said("perf.mean"));
    s.stat(x + third, 144.0, &rate_of(m.map(|m| m.low1)), "FPS", said("perf.1pct_low"));
    s.stat(x + 2.0 * third, 144.0, &rate_of(m.map(|m| m.low01)), "FPS", said("perf.01pct_low"));
    s.stat(x, 169.0, &time_of(m.map(|m| m.p99)), "ms", "P99");
    s.stat(x + third, 169.0, &time_of(m.map(|m| m.longest)), "ms", said("perf.longest"));
    s.card(f, [x, 203.0, column], true);
    s.processor(f, [x, 228.0, column]);

    // Right: the memory, and what must not go wrong.
    let x = PAD + column + GUTTER;
    s.heading(x, 69.0, said("perf.memory"));
    if let Some(r) = &f.detail.ram {
        s.ram(r, [x, 74.0, column]);
    }
    if let Some(v) = &f.detail.vram {
        s.vram(v, [x, 96.0, column]);
        s.pools(v, [x, 121.0, column], ROWS);
    }
    s.heading(x, 205.0, said("perf.runtime"));
    let [there, making, waiting] = f.detail.pipelines;
    let (value, color) = if making + waiting == 0 {
        (there.to_string(), TEXT_PRIMARY)
    } else {
        let open = larp_core::i18n::format("perf.compiling_detail", &[&making, &waiting]);
        (format!("{there} · {open}"), LED_WARN)
    };
    s.line([x, 219.0, column], said("perf.pipelines"), &value, color);
    s.integrity(f, [x, 232.0, column]);
    let build = if specs.build.is_empty() { String::new() } else { format!("Build {}", specs.build) };
    s.text(x, 245.0, FINE, Face::Regular, TEXT_MUTED, &build);
    let hits = larp_core::i18n::format("perf.from_cache", &[&f.detail.cached]);
    s.right(x + column, 245.0, FINE, TEXT_MUTED, &format!("{hits} · {}", lasted(f.detail.uptime_s)));
    s.c
}

#[cfg(test)]
mod tests {
    use super::super::figures::Part;
    use super::*;

    #[test]
    fn the_brand_line_says_the_build_version_and_has_no_long_dash() {
        assert_eq!(BRAND, format!("Legend v{} | Fidelity first.", env!("CARGO_PKG_VERSION")));
        assert!(!BRAND.contains(['\u{2013}', '\u{2014}']));
    }

    #[test]
    fn every_long_frame_reaches_a_column_and_the_newest_is_at_the_right() {
        // 400 columns of 20 ms: frames of 5 ms, one of 70 in the middle.
        let mut times = vec![5.0f32; 1000];
        times[900] = 70.0;
        let columns = columns_of(&times, 400);
        assert_eq!(columns.len(), 400);
        assert_eq!(columns.iter().flatten().copied().fold(0.0, f32::max), 70.0);
        assert!(columns.iter().filter(|c| **c == Some(70.0)).count() >= 4, "70 ms are four columns and a half");
        assert!(columns[399].is_some(), "the newest");
        // 1000 frames of 5 ms are 5 of the graph's 8 seconds: nothing before them.
        assert!(columns[..140].iter().all(Option::is_none));
        assert!(columns_of(&[], 10).iter().all(Option::is_none));
        assert!(columns_of(&times, 0).is_empty());
    }

    #[test]
    fn a_hitch_does_not_flatten_the_usual_frames() {
        assert_eq!(graph_top(7.0, 7.2), 14.0);
        assert_eq!(graph_top(7.0, 400.0), 28.0);
        assert!((graph_top(7.0, 20.0) - 22.4).abs() < 1e-3);
        assert!(graph_top(0.0, 0.0) >= 1.0);
    }

    #[test]
    fn the_graph_names_at_most_two_rates_and_only_ones_it_holds() {
        let at = |top| references(top).iter().map(|r| r.1).collect::<Vec<_>>();
        assert_eq!(at(14.0), ["8.3 ms | 120 FPS", "4.2 ms | 240 FPS"]);
        assert_eq!(at(50.0), ["33.3 ms | 30 FPS", "16.7 ms | 60 FPS"]);
        for top in [1.0f32, 3.0, 8.0, 34.0, 100.0, 500.0] {
            assert!(references(top).len() <= 2 && references(top).iter().all(|r| r.0 < top));
        }
    }

    #[test]
    fn too_many_pools_are_folded_and_nothing_is_lost() {
        let part = |name, bytes| Part { name, bytes, color: CYAN };
        let parts: Vec<Part> = [("a", 50), ("b", 40), ("c", 3), ("d", 30), ("e", 2)].map(|(n, b)| part(n, b)).to_vec();
        let folded = fold(&parts, 4);
        assert_eq!(folded.len(), 4);
        assert_eq!(folded.iter().map(|p| p.1).sum::<u64>(), 125);
        assert_eq!(folded.iter().filter(|p| p.0 == said("perf.smaller_pools")).map(|p| p.1).sum::<u64>(), 5);
        assert_eq!(fold(&parts, 10).len(), 5);
    }

    #[test]
    fn a_long_name_is_cut_to_its_room() {
        assert_eq!(cut("streamed textures", |t| t.chars().count() <= 20), "streamed textures");
        assert_eq!(cut("streamed textures", |t| t.chars().count() <= 9), "streamed…");
        assert_eq!(cut("x", |_| false), "");
    }
}
