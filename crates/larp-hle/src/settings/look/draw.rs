//! How the settings menu looks: obsidian glass with a fine Vice Sunset line
//! under the brand, quiet cards for the list and its explanation, the row
//! picked in a warm wash with an amber bar, and beside every option a pill
//! that says whether a change acts at once or at the next start.
//!
//! Laid out on a 1920 x 1080 reference kept in the middle of the output.
//! Most tabs take the whole of it; a tab whose options change the game's
//! picture takes a panel at the left only, so that the picture stays in
//! sight beside it.
//!
//! The look is Legend[FAC]'s. How a text is broken into lines, where rows
//! begin and end, how the list scrolls and how the keys stand at the foot
//! are from the painter there was before, after Darner's F1 menu.

use larp_gpu::overlay::canvas::{Align, Canvas, Face, width};
use larp_gpu::overlay::glass::{
    AMBER, Along, BEVEL, CANVAS_BG, INPUT_BORDER, LED_OK, LED_WARN, PANEL_HOVER, PANEL_RAISED, PANEL_RECESSED, Rgb,
    TEXT_MUTED, TEXT_PRIMARY, TEXT_SECONDARY, WARM,
};

use super::{Badge, Control, Line, ListLayout, View};

/// Where the parts of the menu are, in the reference's units.
pub(super) struct Frame {
    /// The glass the menu is on, if it is not the whole picture.
    panel: Option<[f32; 4]>,
    /// The head's middle, and its line's top.
    head: (f32, f32),
    /// The tabs' top and bottom.
    tabs: (f32, f32),
    list: [f32; 4],
    help: [f32; 4],
    /// The foot's middle (its last line's).
    foot: f32,
    pub(super) row: f32,
    heading: f32,
    /// The sizes of the brand, the rows' text, the explanation and the foot.
    sizes: [f32; 4],
}

static WIDE: Frame = Frame {
    panel: None,
    head: (56.0, 84.0),
    tabs: (98.0, 140.0),
    list: [48.0, 156.0, 1140.0, 822.0],
    help: [1208.0, 156.0, 664.0, 822.0],
    foot: 1030.0,
    row: 54.0,
    heading: 44.0,
    sizes: [34.0, 21.0, 20.0, 18.0],
};

static COMPACT: Frame = Frame {
    panel: Some([32.0, 32.0, 800.0, 1016.0]),
    head: (64.0, 88.0),
    tabs: (98.0, 136.0),
    list: [52.0, 148.0, 760.0, 570.0],
    help: [52.0, 730.0, 760.0, 212.0],
    foot: 1020.0,
    row: 42.0,
    heading: 36.0,
    sizes: [27.0, 18.0, 16.0, 15.0],
};

/// The room between a card's edge and what is in it.
const INSET: f32 = 24.0;
/// Before a heading that is not the first line.
const APART: f32 = 12.0;

impl Frame {
    pub(super) fn of(compact: bool) -> &'static Frame {
        if compact { &COMPACT } else { &WIDE }
    }

    /// Between which the list's lines are, above the count at its foot.
    pub(super) fn lines(&self) -> (f32, f32) {
        (self.list[1] + 10.0, self.list[1] + self.list[3] - 34.0)
    }

    /// Where each line begins and ends before any scrolling.
    pub(super) fn bounds(&self, lines: &[Line]) -> Vec<(f32, f32)> {
        let mut y = self.lines().0;
        let mut bounds = Vec::with_capacity(lines.len());
        for (i, line) in lines.iter().enumerate() {
            let high = match line {
                Line::Heading(_) => {
                    y += if i > 0 { APART } else { 0.0 };
                    self.heading
                }
                Line::Row { .. } => self.row,
            };
            bounds.push((y, y + high));
            y += high;
        }
        bounds
    }
}

/// The menu being drawn: reference units in, pixels out.
struct Sheet {
    c: Canvas,
    k: f32,
    ox: f32,
    oy: f32,
    /// The text's own scale (letters and keys, not the layout).
    text: f32,
}

impl Sheet {
    fn x(&self, v: f32) -> f32 {
        self.ox + v * self.k
    }

    fn y(&self, v: f32) -> f32 {
        self.oy + v * self.k
    }

    /// A text with its middle at `mid`; its width.
    fn text(&mut self, x: f32, mid: f32, size: f32, face: Face, color: Rgb, text: &str) -> f32 {
        self.put(x, mid, size, face, color, Align::Left, text)
    }

    /// One that ends at `x`.
    fn right(&mut self, x: f32, mid: f32, size: f32, face: Face, color: Rgb, text: &str) -> f32 {
        self.put(x, mid, size, face, color, Align::Right, text)
    }

    #[allow(clippy::too_many_arguments)]
    fn put(&mut self, x: f32, mid: f32, size: f32, face: Face, color: Rgb, align: Align, text: &str) -> f32 {
        let px = size * self.k * self.text;
        // (Segoe UI's capitals are 0.7 of its size high.)
        let base = (self.y(mid) + px * 0.35).round();
        let x = self.x(x);
        // (The tests lay out a menu of no size: its texts are only measured.)
        let wide = if cfg!(test) && self.c.w == 1 { width(px, face, text) } else { self.c.text(x, base, px, face, color, align, text) };
        #[cfg(test)]
        tests::drawn(text, if align == Align::Right { x - wide } else { x }, base, wide, px);
        wide / self.k
    }

    fn width(&self, size: f32, face: Face, text: &str) -> f32 {
        width(size * self.k * self.text, face, text) / self.k
    }

    fn px(&self, [x, y, w, h]: [f32; 4]) -> [f32; 4] {
        // On whole pixels: an edge between two is a blur.
        let (x0, y0) = (self.x(x).round(), self.y(y).round());
        [x0, y0, (self.x(x + w).round() - x0).max(1.0), (self.y(y + h).round() - y0).max(1.0)]
    }

    fn rect(&mut self, at: [f32; 4], r: f32, color: Rgb, alpha: f32) {
        let at = self.px(at);
        self.c.rect(at, r * self.k, color, alpha);
    }

    fn sunset(&mut self, at: [f32; 4], r: f32) {
        let at = self.px(at);
        self.c.sunset(at, r * self.k, Along::Across);
    }

    /// A hairline across.
    fn hair(&mut self, x: f32, y: f32, w: f32) {
        let (x0, y0) = (self.x(x), self.y(y).round());
        let w = w * self.k;
        self.c.rect([x0, y0, w, 1.0], 0.0, BEVEL, 1.0);
    }

    /// A card: a step lighter than the ground, with a fine edge.
    fn card(&mut self, at: [f32; 4], color: Rgb, alpha: f32) {
        self.rect(at, 10.0, color, alpha);
        let (px, thick) = (self.px(at), self.k.round().max(1.0));
        self.c.edge(px, 10.0 * self.k, thick, BEVEL, 1.0);
    }

    fn led(&mut self, x: f32, y: f32, r: f32, color: Rgb) {
        let (x, y, r) = (self.x(x), self.y(y), r * self.k);
        self.c.led(x, y, r, color);
    }

    fn chevron(&mut self, x: f32, mid: f32, high: f32, right: bool, color: Rgb) {
        let at = (self.x(x), self.y(mid));
        self.c.chevron(at, high * self.k, right, color);
    }

    /// `text` cut with an ellipsis to fit `room`.
    fn fitted(&self, text: &str, size: f32, face: Face, room: f32) -> String {
        if self.width(size, face, text) <= room {
            return text.to_owned();
        }
        let chars: Vec<char> = text.chars().collect();
        // The longest start that fits, by halves.
        let (mut fits, mut not) = (0, chars.len());
        let cut = |n: usize| chars[..n].iter().collect::<String>().trim_end().to_owned() + "\u{2026}";
        while not - fits > 1 {
            let n = (fits + not) / 2;
            if self.width(size, face, &cut(n)) <= room { fits = n } else { not = n }
        }
        cut(fits)
    }

    /// `text` broken into lines no wider than `room`.
    fn wrap(&self, text: &str, size: f32, face: Face, room: f32) -> Vec<String> {
        // Chinese is broken between any two letters, the others between words.
        let wide = text.chars().any(|c| larp_core::i18n::char_width(c) > 1);
        let pieces: Vec<String> = if wide {
            text.chars().map(String::from).collect()
        } else {
            text.split_whitespace().map(|w| format!("{w} ")).collect()
        };
        let mut lines = Vec::new();
        let mut line = String::new();
        for piece in pieces {
            let longer = format!("{line}{piece}");
            if !line.is_empty() && self.width(size, face, longer.trim_end()) > room {
                lines.push(line.trim_end().to_owned());
                line = piece;
            } else {
                line = longer;
            }
        }
        if !line.trim().is_empty() {
            lines.push(line.trim_end().to_owned());
        }
        lines
    }

    /// A pill that ends at `right`, at least `least` wide; where it begins.
    fn pill(&mut self, right: f32, mid: f32, size: f32, color: Rgb, text: &str, least: f32) -> f32 {
        let word = self.width(size, Face::Strong, text);
        let (wide, high) = ((word + size * 1.3).max(least), size * 1.65 * self.text);
        let at = [right - wide, mid - high / 2.0, wide, high];
        self.rect(at, high / 2.0, PANEL_RAISED, 0.9);
        self.rect(at, high / 2.0, color, 0.20);
        self.text(right - (wide + word) / 2.0, mid, size, Face::Strong, color, text);
        right - wide
    }

    /// A key as a cap: the keyboard's square, a pad's letter round.
    fn key(&mut self, right: f32, mid: f32, size: f32, name: &str, round: bool) -> f32 {
        let word = self.width(size, Face::Strong, name);
        let high = size * 1.75 * self.text;
        let wide = if round { high.max(word + size * 0.7) } else { (word + size).max(high) };
        let at = [right - wide, mid - high / 2.0, wide, high];
        let r = if round { high / 2.0 } else { 5.0 };
        self.rect(at, r, PANEL_HOVER, 1.0);
        let (px, thick) = (self.px(at), self.k.round().max(1.0));
        self.c.edge(px, r * self.k, thick, TEXT_MUTED, 0.75);
        self.text(right - (wide + word) / 2.0, mid, size, Face::Strong, TEXT_PRIMARY, name);
        wide
    }
}

/// The menu painted: the picture, and where its top left corner goes.
pub(super) struct Picture {
    pub(super) canvas: Canvas,
    pub(super) at: (u32, u32),
}

/// The menu as `v` has it for an output `w` x `h`; none for one too small.
pub(super) fn paint(v: &View, w: u32, h: u32) -> Option<Picture> {
    if w < 64 || h < 36 {
        return None;
    }
    let frame = Frame::of(v.compact);
    let k = (w as f32 / 1920.0).min(h as f32 / 1080.0);
    let (ox, oy) = ((w as f32 - 1920.0 * k) / 2.0, (h as f32 - 1080.0 * k) / 2.0);
    let solid = 1.0 - f32::from(v.see) / 100.0;
    let mut at = (0, 0);
    let canvas = match frame.panel {
        None => {
            let mut c = Canvas::new(w, h);
            c.clear(CANVAS_BG, solid);
            c
        }
        Some([x, y, wide, high]) => {
            at = ((ox + x * k).round() as u32, (oy + y * k).round() as u32);
            Canvas::new((wide * k).round() as u32, (high * k).round() as u32)
        }
    };
    let mut s = Sheet { c: canvas, k, ox: ox - at.0 as f32, oy: oy - at.1 as f32, text: v.text };
    if let Some(panel) = frame.panel {
        s.rect(panel, 14.0, CANVAS_BG, solid);
        let (px, thick) = (s.px(panel), k.round().max(1.0));
        s.c.edge(px, 14.0 * k, thick, INPUT_BORDER, 1.0);
    }
    all(&mut s, v, frame);
    Some(Picture { canvas: s.c, at })
}

/// Everything that is on the glass.
fn all(s: &mut Sheet, v: &View, frame: &Frame) {
    head(s, v, frame);
    tabs(s, v, frame);
    // While a value is chosen beside a small explanation, its list takes the rows' place.
    if v.compact && v.choosing.is_some() {
        s.card(frame.list, PANEL_RECESSED, 0.80);
        let [x, y, wide, high] = frame.list;
        let top = y + 34.0;
        s.text(x + INSET, top, frame.sizes[1], Face::Strong, TEXT_PRIMARY, &v.help_title);
        choices(s, v, [x + INSET, top + 32.0, wide - 2.0 * INSET, y + high - 14.0 - top - 32.0], frame.sizes[1]);
    } else {
        list(s, v, frame);
    }
    help(s, v, frame);
    foot(s, v, frame);
    if v.ask_reset {
        reset(s, v, frame);
    }
}

/// The brand, large only here: the name, the build, the promise.
fn head(s: &mut Sheet, v: &View, frame: &Frame) {
    let ((mid, line), size) = (frame.head, frame.sizes[0]);
    let (x0, x1) = (frame.list[0], frame.list[0].max(frame.help[0] + frame.help[2]));
    // (The brand keeps its size whatever the text's is.)
    let kept = std::mem::replace(&mut s.text, 1.0);
    let mut x = x0;
    x += s.text(x, mid, size, Face::Strong, TEXT_PRIMARY, "LEGEND") + size * 0.24;
    x += s.text(x, mid, size, Face::Strong, AMBER, "[FAC]") + size * 0.50;
    x += s.text(x, mid + size * 0.10, size * 0.58, Face::Regular, TEXT_SECONDARY, concat!("v", env!("CARGO_PKG_VERSION"))) + size * 0.42;
    x += s.text(x, mid + size * 0.08, size * 0.58, Face::Regular, TEXT_MUTED, "|") + size * 0.42;
    s.text(x, mid + size * 0.10, size * 0.62, Face::Light, TEXT_SECONDARY, "Fidelity first.");
    s.right(x1, mid + size * 0.10, size * 0.62, Face::Light, TEXT_MUTED, &v.title);
    s.text = kept;
    s.sunset([x0, line, x1 - x0, 3.0], 1.5);
}

/// The tabs' names in a strip that slides until the one shown is in sight,
/// with the keys that turn them at both ends.
fn tabs(s: &mut Sheet, v: &View, frame: &Frame) {
    let (y0, y1) = frame.tabs;
    let (mid, size) = ((y0 + y1) / 2.0 - 1.0, frame.sizes[1]);
    let (x0, x1) = (frame.list[0], frame.list[0].max(frame.help[0] + frame.help[2]));
    let (key_l, key_r) = if v.pad { ("LB", "RB") } else { ("Q", "E") };
    let key = size * 0.68;
    let cap = (s.width(key, Face::Strong, key_l) + key).max(key * 1.75 * s.text);
    s.key(x0 + cap, mid, key, key_l, false);
    let room = x1 - x0 - 2.0 * (cap + 16.0);
    let gap = size * 1.7;
    let widths: Vec<f32> = v.tabs.iter().map(|n| s.width(size, Face::Strong, n)).collect();
    let long = widths.iter().sum::<f32>() + gap * widths.len().saturating_sub(1) as f32;
    let start: f32 = widths[..v.tab].iter().sum::<f32>() + gap * v.tab as f32;
    // The tab shown with a piece of the next, as far as the strip goes.
    let shift = (start + widths[v.tab] + if v.tab + 1 < widths.len() { gap * 2.2 } else { 0.0 } - room).clamp(0.0, (long - room).max(0.0));
    let left = x0 + cap + 16.0;
    let mut x = left - shift;
    for (i, name) in v.tabs.iter().enumerate() {
        let (from, to) = (x, x + widths[i]);
        x = to + gap;
        // One the strip's end cuts is left out, as is what is past it.
        if from < left - 0.5 || to > left + room + 0.5 {
            continue;
        }
        if i == v.tab {
            s.text(from, mid, size, Face::Strong, TEXT_PRIMARY, name);
            s.sunset([from, y1 - 4.0, widths[i], 3.0], 1.5);
        } else {
            s.text(from, mid, size, Face::Regular, TEXT_SECONDARY, name);
        }
    }
    let end = (left + (long - shift).min(room) + 16.0 + cap).min(x1);
    s.key(end, mid, key, key_r, false);
    s.hair(x0, y1, x1 - x0);
}

fn badge(v: &View, badge: Badge) -> (&str, Rgb) {
    match badge {
        Badge::Live => (&v.words.live, LED_OK),
        Badge::Restart => (&v.words.restart, LED_WARN),
    }
}

/// The list: headings and rows, the row picked, where it is and how much
/// there is.
fn list(s: &mut Sheet, v: &View, frame: &Frame) {
    s.card(frame.list, PANEL_RECESSED, 0.80);
    let [x0, y0, wide, high] = frame.list;
    let (top, bottom) = frame.lines();
    let ListLayout { bounds, scroll } = &v.layout;
    let size = frame.sizes[1];
    let small = size * 0.62;
    // The columns, the same for every row: the pill at the right, the controls, the values.
    let pills = [Badge::Live, Badge::Restart]
        .map(|b| s.width(small, Face::Strong, badge(v, b).0) + small * 1.3)
        .into_iter()
        .fold(0.0, f32::max);
    let end = x0 + wide - INSET;
    let controls = end - pills - 20.0;
    let count = |control: &Control| match control {
        Control::Choice { at: Some(i), of } if *of > 1 => format!("{} / {of}", i + 1),
        _ => String::new(),
    };
    let (mut counts, mut room) = (0.0f32, 0.0f32);
    for l in &v.lines {
        if let Line::Row { control, .. } = l {
            counts = counts.max(s.width(size * 0.72, Face::Regular, &count(control)));
            room = room.max(match control {
                Control::Switch(_) => 46.0,
                Control::Slider { .. } => TRACK,
                Control::Choice { .. } => 0.0,
            });
        }
    }
    let values = controls - room.max(if counts > 0.0 { counts + 58.0 } else { 0.0 }) - 16.0;
    let mut place = (0, 0);
    for (i, (l, &(from, to))) in v.lines.iter().zip(bounds).enumerate() {
        if matches!(l, Line::Row { .. }) {
            place.1 += 1;
            if i == v.picked {
                place.0 = place.1;
            }
        }
        let (from, to) = (from - scroll, to - scroll);
        if from < top - 0.5 || to > bottom + 0.5 {
            continue;
        }
        let mid = (from + to) / 2.0;
        match l {
            Line::Heading(title) => {
                // Not left at the foot without its first row.
                if bounds.get(i + 1).is_none_or(|&(_, next)| next - scroll <= bottom + 0.5) {
                    s.text(x0 + INSET, mid + 4.0, size * 0.68, Face::Strong, TEXT_MUTED, title);
                }
            }
            Line::Row { label, value, control, dim, pending, badge: pill } => {
                let picked = i == v.picked;
                if picked {
                    let at = [x0 + 8.0, from + 1.0, wide - 20.0, to - from - 2.0];
                    s.rect(at, 6.0, WARM, 0.95);
                    s.rect(at, 6.0, AMBER, 0.07);
                    s.rect([x0 + 8.0, from + 8.0, 4.0, to - from - 16.0], 2.0, AMBER, 1.0);
                } else if !matches!(v.lines.get(i + 1), None | Some(Line::Heading(_))) && i + 1 != v.picked {
                    s.hair(x0 + INSET, to, wide - 2.0 * INSET);
                }
                let ink = if *dim { TEXT_MUTED } else { TEXT_PRIMARY };
                if *pending {
                    s.led(x0 + INSET - 6.0, mid, 3.0, LED_WARN);
                }
                let face = if picked { Face::Strong } else { Face::Regular };
                let taken = s.width(size, Face::Regular, value).min((values - x0) * 0.5);
                let label = s.fitted(label, size, face, values - taken - 18.0 - x0 - INSET - 6.0);
                s.text(x0 + INSET + 6.0, mid, size, face, ink, &label);
                let shown = s.fitted(value, size, Face::Regular, (values - x0) * 0.5);
                let value_ink = if *dim { TEXT_MUTED } else if picked { TEXT_PRIMARY } else { TEXT_SECONDARY };
                s.right(values, mid, size, Face::Regular, value_ink, &shown);
                let quiet = if picked { TEXT_PRIMARY } else { TEXT_MUTED };
                match control {
                    Control::Switch(on) => switch(s, controls, mid, *on),
                    Control::Slider { at, zero } => slider(s, controls, mid, *at, *zero, picked),
                    Control::Choice { of, .. } => {
                        if *of > 1 {
                            s.chevron(controls - 6.0, mid, size * 0.62, true, quiet);
                            s.chevron(controls - 34.0, mid, size * 0.62, false, quiet);
                            s.right(controls - 54.0, mid, size * 0.72, Face::Regular, TEXT_MUTED, &count(control));
                        }
                    }
                }
                if let Some(b) = pill {
                    let (word, color) = badge(v, *b);
                    s.pill(end, mid, small, color, word, pills);
                }
            }
        }
    }
    // Where the row picked is in the list, and how much is above and below.
    if place.0 > 0 {
        let at = y0 + high - 18.0;
        s.text(x0 + INSET + 6.0, at, size * 0.72, Face::Regular, TEXT_MUTED, &format!("{} / {}", place.0, place.1));
    }
    let total = bounds.last().map_or(0.0, |b| b.1) - top;
    if total > bottom - top + 0.5 {
        let room = bottom - top;
        let from = top + room * (scroll / total);
        s.rect([x0 + wide - 9.0, top, 4.0, room], 2.0, INPUT_BORDER, 0.5);
        s.rect([x0 + wide - 9.0, from, 4.0, (room * room / total).min(bottom - from)], 2.0, TEXT_MUTED, 0.9);
    }
}

/// How wide a slider's track is.
const TRACK: f32 = 190.0;

fn switch(s: &mut Sheet, right: f32, mid: f32, on: bool) {
    let (wide, high) = (46.0, 24.0);
    let at = [right - wide, mid - high / 2.0, wide, high];
    if on {
        s.sunset(at, high / 2.0);
    } else {
        s.rect(at, high / 2.0, INPUT_BORDER, 1.0);
    }
    let r = high / 2.0 - 3.0;
    let x = if on { right - high / 2.0 } else { right - wide + high / 2.0 };
    s.rect([x - r, mid - r, 2.0 * r, 2.0 * r], r, if on { TEXT_PRIMARY } else { TEXT_SECONDARY }, 1.0);
}

/// A slider: where it stands (`at`, of the whole track) and where the
/// game's own value is, which it fills from.
fn slider(s: &mut Sheet, right: f32, mid: f32, at: f32, zero: f32, picked: bool) {
    let left = right - TRACK + 8.0;
    let wide = TRACK - 16.0;
    let place = |v: f32| left + wide * v.clamp(0.0, 1.0);
    s.rect([left, mid - 2.0, wide, 4.0], 2.0, INPUT_BORDER, 1.0);
    s.rect([place(zero) - 1.0, mid - 7.0, 2.0, 14.0], 0.0, TEXT_MUTED, 0.9);
    let (from, to) = (place(at.min(zero)), place(at.max(zero)));
    if to - from > 0.5 {
        s.sunset([from, mid - 2.0, to - from, 4.0], 0.0);
    }
    let r = if picked { 7.5 } else { 6.0 };
    s.rect([place(at) - r, mid - r, 2.0 * r, 2.0 * r], r, if picked { TEXT_PRIMARY } else { TEXT_SECONDARY }, 1.0);
}

/// From one value to the next.
fn choice_step(s: &Sheet, size: f32) -> f32 {
    size * 1.75 * s.text.max(1.0).sqrt()
}

/// The values of the row picked, as many as fit, around the one it has (or
/// the one the cursor is on); where they end.
fn choices(s: &mut Sheet, v: &View, [x, y, wide, high]: [f32; 4], size: f32) -> f32 {
    let step = choice_step(s, size);
    let fit = ((high / step).floor() as usize).max(1);
    let middle = v.choosing.or_else(|| v.options.iter().position(|o| o.1)).unwrap_or(0);
    let first = middle.saturating_sub(fit / 2).min(v.options.len().saturating_sub(fit));
    let mut at = y + step / 2.0;
    for (i, (name, current)) in v.options.iter().enumerate().skip(first).take(fit) {
        if v.choosing == Some(i) {
            s.rect([x - 10.0, at - step / 2.0 + 1.0, wide + 20.0, step - 2.0], 6.0, WARM, 1.0);
            s.rect([x - 10.0, at - step / 2.0 + 1.0, wide + 20.0, step - 2.0], 6.0, AMBER, 0.12);
            s.rect([x - 10.0, at - step / 2.0 + 6.0, 4.0, step - 12.0], 2.0, AMBER, 1.0);
        }
        if *current {
            s.led(x + 8.0, at, 4.0, AMBER);
        }
        let (face, ink) = if *current || v.choosing == Some(i) { (Face::Strong, TEXT_PRIMARY) } else { (Face::Regular, TEXT_SECONDARY) };
        let name = s.fitted(name, size, face, wide - 26.0);
        s.text(x + 24.0, at, size, face, ink, &name);
        at += step;
    }
    // More than fit: how many there are, so that none is taken for missing.
    if v.options.len() > fit {
        let last = first + fit;
        s.right(x + wide, at - step / 2.0, size * 0.75, Face::Regular, TEXT_MUTED, &format!("{} - {last} / {}", first + 1, v.options.len()));
    }
    at - step / 2.0
}

/// What the row picked does, its values, and when a change acts. A long explanation in large
/// letters takes smaller ones, as far as it needs to, rather than lose its end.
fn help(s: &mut Sheet, v: &View, frame: &Frame) {
    s.card(frame.help, PANEL_RECESSED, 0.80);
    let chosen = s.text;
    while !explain(s, v, frame, false) && s.text > LEAST_TEXT {
        s.text = (s.text - 0.1).max(LEAST_TEXT);
    }
    explain(s, v, frame, true);
    s.text = chosen;
}

/// The smallest scale the explanation and the foot go down to.
const LEAST_TEXT: f32 = 0.8;

/// Draws the explanation (`draw`), or only says whether all of it has its room.
fn explain(s: &mut Sheet, v: &View, frame: &Frame, draw: bool) -> bool {
    let [x0, y0, wide, high] = frame.help;
    let (x, room) = (x0 + INSET, wide - 2.0 * INSET);
    let end = y0 + high - 12.0;
    let size = frame.sizes[2];
    let step = size * 1.5 * s.text;
    // The title, with the pill beside it.
    let large = size * 1.25;
    let mut y = y0 + if v.compact { 26.0 } else { 40.0 };
    if draw {
        let mut title_room = room;
        if let Some(b) = v.badge {
            let (word, color) = badge(v, b);
            let from = s.pill(x + room, y, size * 0.70, color, word, 0.0);
            title_room = from - x - 14.0;
        }
        let title = s.fitted(&v.help_title, large, Face::Strong, title_room);
        s.text(x, y, large, Face::Strong, TEXT_PRIMARY, &title);
    }
    y += large * 0.5 * s.text + if v.compact { 10.0 } else { 16.0 };
    if draw {
        s.sunset([x, y, room, 2.0], 1.0);
    }
    y += step / 2.0 + if v.compact { 8.0 } else { 16.0 };
    // What is said under the values, measured first: the values get the rest.
    let mut said: Vec<(String, f32, Rgb)> = Vec::new();
    for note in &v.notes {
        // After a tab: plain help behind what the pill says in words.
        let (when, plain) = note.split_once('\t').unwrap_or((note.as_str(), ""));
        for (part, ink) in [(when, TEXT_SECONDARY), (plain, TEXT_MUTED)] {
            said.extend(s.wrap(part, size * 0.9, Face::Regular, room).into_iter().map(|l| (l, size * 0.9, ink)));
        }
    }
    let mut text = s.wrap(&v.help_text, size, Face::Regular, room);
    let valued = v.options.len() > 1 && !v.compact;
    // (Of the values at least three, or all.)
    let rows = if valued { 10.0 + step * 1.25 + 14.0 + v.options.len().min(3) as f32 * choice_step(s, size) } else { 0.0 };
    let under = rows + if said.is_empty() { 0.0 } else { 8.0 + said.len() as f32 * step };
    let lines = ((end - under - y) / step + 0.5).floor().max(0.0) as usize;
    if !draw {
        return text.len() <= lines;
    }
    if text.len() > lines {
        #[cfg(test)]
        tests::cut(&v.help_title);
        text.truncate(lines.max(1));
        if let Some(last) = text.last_mut() {
            *last = s.fitted(&format!("{last}\u{2026}"), size, Face::Regular, room);
        }
    }
    for l in text {
        s.text(x, y, size, Face::Regular, TEXT_SECONDARY, &l);
        y += step;
    }
    if valued {
        y += 10.0;
        s.text(x, y, size * 0.75, Face::Strong, TEXT_MUTED, &v.words.options);
        y += step * 0.75;
        let rest = end - y - said.len() as f32 * step - 14.0;
        y = choices(s, v, [x, y, room, rest], size) + step * 0.5;
    }
    if !said.is_empty() {
        y += if v.compact { 4.0 } else { 8.0 };
    }
    for (l, size, ink) in said {
        if y > end - step / 2.0 {
            break;
        }
        s.text(x, y, size, Face::Regular, ink, &l);
        y += step;
    }
    true
}

/// The keys and what they do, at the right, over as many lines as they
/// need; at the left what the menu has to say. Smaller than chosen where it would reach into the
/// cards above.
fn foot(s: &mut Sheet, v: &View, frame: &Frame) {
    let chosen = s.text;
    let cards = (frame.list[1] + frame.list[3]).max(frame.help[1] + frame.help[3]);
    while foot_top(s, v, frame, false) < cards + 4.0 && s.text > LEAST_TEXT {
        s.text = (s.text - 0.1).max(LEAST_TEXT);
    }
    foot_top(s, v, frame, true);
    s.text = chosen;
}

/// Draws the foot (`draw`), or only measures it; where it begins.
fn foot_top(s: &mut Sheet, v: &View, frame: &Frame, draw: bool) -> f32 {
    let (x0, x1) = (frame.list[0], frame.list[0].max(frame.help[0] + frame.help[2]));
    let size = frame.sizes[3];
    let mut mid = frame.foot;
    let mut right = x1;
    // (Beside its strip the tabs' keys are shown already: the small foot leaves them out.)
    let shown: Vec<_> = v.words.buttons.iter().filter(|b| !(v.compact && b.1 == 'T')).collect();
    for (word, key) in shown.into_iter().rev() {
        let long = button(s, None, mid, size, word, *key, v.pad);
        if right - long < x0 && right < x1 {
            right = x1;
            mid -= size * 2.1 * s.text;
        }
        if draw {
            button(s, Some(right), mid, size, word, *key, v.pad);
        }
        right -= long + size * 1.3;
    }
    let mut top = mid;
    if let Some(note) = &v.foot_note {
        let word = s.width(size, Face::Regular, note);
        let (at, room) = if !v.compact && word <= right - x0 - 20.0 {
            (mid, right - x0 - 20.0)
        } else if v.compact {
            (mid - size * 2.1 * s.text, x1 - x0 - 16.0)
        } else {
            (frame.foot + 30.0, x1 - x0 - 16.0)
        };
        top = top.min(at);
        if draw {
            s.led(x0 + 6.0, at, 3.5, LED_WARN);
            let note = s.fitted(note, size, Face::Regular, room);
            s.text(x0 + 18.0, at, size, Face::Regular, TEXT_PRIMARY, &note);
        }
    }
    // (A key's cap is the highest of it.)
    top - size * 0.85 * 1.75 / 2.0 * s.text
}

/// A key and its word, ending at `right` (none: only measured); how long
/// both are.
fn button(s: &mut Sheet, right: Option<f32>, mid: f32, size: f32, word: &str, key: char, pad: bool) -> f32 {
    let name = match (key, pad) {
        ('T', true) => "LB / RB",
        ('T', false) => "Q / E",
        ('A', false) => "Enter",
        ('X', false) => "Space",
        ('Y', false) => "F",
        ('B', false) => "Esc",
        ('A', true) => "A",
        ('X', true) => "X",
        ('Y', true) => "Y",
        _ => "B",
    };
    let round = pad && key != 'T';
    let key_size = size * 0.85;
    let long = s.width(size, Face::Regular, word);
    let Some(right) = right else {
        let (word, high) = (s.width(key_size, Face::Strong, name), key_size * 1.75 * s.text);
        let cap = if round { high.max(word + key_size * 0.7) } else { (word + key_size).max(high) };
        return long + size * 0.55 + cap;
    };
    s.right(right, mid, size, Face::Regular, TEXT_SECONDARY, word);
    let cap = s.key(right - long - size * 0.55, mid, key_size, name, round);
    long + size * 0.55 + cap
}

/// Whether to reset the tab, asked over the rest.
fn reset(s: &mut Sheet, v: &View, frame: &Frame) {
    let all = frame.panel.unwrap_or([-4000.0, -4000.0, 10000.0, 10000.0]);
    s.rect(all, if frame.panel.is_some() { 14.0 } else { 0.0 }, CANVAS_BG, 0.72);
    let (x0, x1) = (frame.list[0], frame.list[0].max(frame.help[0] + frame.help[2]));
    let wide = 820.0f32.min(x1 - x0 - 24.0);
    let size = frame.sizes[2];
    let room = wide - 64.0;
    let title = s.wrap(&v.words.reset_title, size * 1.45, Face::Strong, room);
    let text = s.wrap(&v.words.reset_text, size, Face::Regular, room);
    let (title_step, step) = (size * 1.9 * s.text, size * 1.5 * s.text);
    let high = 92.0 + title.len() as f32 * title_step + text.len() as f32 * step + 78.0;
    let (x, y) = ((x0 + x1 - wide) / 2.0, 540.0 - high / 2.0);
    s.card([x, y, wide, high], PANEL_RAISED, 1.0);
    s.sunset([x + 32.0, y + 26.0, room, 3.0], 1.5);
    let mut mid = y + 46.0 + title_step / 2.0;
    for l in &title {
        s.text(x + 32.0, mid, size * 1.45, Face::Strong, TEXT_PRIMARY, l);
        mid += title_step;
    }
    mid += 2.0;
    for l in &text {
        s.text(x + 32.0, mid, size, Face::Regular, TEXT_SECONDARY, l);
        mid += step;
    }
    let (foot, size) = (y + high - 40.0, frame.sizes[3]);
    let mut right = x + wide - 32.0;
    right -= button(s, Some(right), foot, size, &v.words.no, 'B', v.pad) + size * 1.6;
    button(s, Some(right), foot, size, &v.words.yes, 'A', v.pad);
}

/// What was drawn, for the tests: every text with its box, and the explanations that were cut.
#[cfg(test)]
pub(super) mod tests {
    use super::*;
    use std::cell::RefCell;

    pub(in super::super) struct Drawn {
        pub(in super::super) text: String,
        /// Left, top, right and bottom of its letters (without accents above capitals).
        pub(in super::super) at: [f32; 4],
    }

    thread_local! {
        static DRAWN: RefCell<Vec<Drawn>> = const { RefCell::new(Vec::new()) };
        static CUT: RefCell<Vec<String>> = const { RefCell::new(Vec::new()) };
    }

    pub(super) fn drawn(text: &str, x: f32, base: f32, wide: f32, px: f32) {
        DRAWN.with_borrow_mut(|d| d.push(Drawn { text: text.to_owned(), at: [x, base - px * 0.72, x + wide, base + px * 0.22] }));
    }

    pub(super) fn cut(what: &str) {
        CUT.with_borrow_mut(|c| c.push(what.to_owned()));
    }

    /// The menu (or only its explanation) laid out at its reference size, with nothing painted:
    /// its texts, and the explanations that lost their end.
    pub(in super::super) fn laid_out(v: &View, explanation: bool) -> (Vec<Drawn>, Vec<String>) {
        let mut s = Sheet { c: Canvas::new(1, 1), k: 1.0, ox: 0.0, oy: 0.0, text: v.text };
        if explanation { help(&mut s, v, Frame::of(v.compact)) } else { all(&mut s, v, Frame::of(v.compact)) };
        (DRAWN.take(), CUT.take())
    }
}
