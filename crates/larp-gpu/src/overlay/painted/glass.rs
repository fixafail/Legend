// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Obsidian glass and Vice Sunset: the colours of the Legend[FAC] launcher
//! (`apps/legend-launcher/src/theme.rs`) and the shapes the performance
//! panels and the settings menu are drawn with. Everything is in pixels;
//! edges are smoothed by how much of a pixel a shape covers.

use super::canvas::Canvas;

pub type Rgb = [u8; 3];

pub const TEXT_PRIMARY: Rgb = [0xF2, 0xF3, 0xFA];
pub const TEXT_SECONDARY: Rgb = [0xBC, 0xC2, 0xD6];
/// The launcher's secondary and muted texts are made for its solid ground;
/// through glass the scene lifts the ground, so the panels' are a step
/// lighter.
pub const TEXT_MUTED: Rgb = [0x98, 0xA0, 0xBA];
pub const CANVAS_BG: Rgb = [0x0B, 0x0C, 0x14];
pub const PANEL_RECESSED: Rgb = [0x14, 0x17, 0x25];
pub const PANEL_RAISED: Rgb = [0x1B, 0x1F, 0x30];
pub const PANEL_HOVER: Rgb = [0x24, 0x2A, 0x3E];
pub const BEVEL: Rgb = [0x23, 0x28, 0x3A];
pub const INPUT_BORDER: Rgb = [0x30, 0x36, 0x4C];
pub const AMBER: Rgb = [0xFF, 0x7A, 0x1A];
pub const PINK: Rgb = [0xFF, 0x3D, 0x7F];
/// The warm wash behind what is picked.
pub const WARM: Rgb = [0x2A, 0x18, 0x22];
pub const CYAN: Rgb = [0x4C, 0xC9, 0xF0];
pub const LED_OK: Rgb = [0x22, 0xC5, 0x5E];
pub const LED_WARN: Rgb = [0xF5, 0x9E, 0x0B];
pub const LED_ERR: Rgb = [0xEF, 0x44, 0x44];

/// Which way the Vice Sunset runs: amber to pink from left to right, or
/// from top to bottom.
#[derive(Clone, Copy, PartialEq)]
pub enum Along {
    Across,
    Down,
}

fn mix(a: Rgb, b: Rgb, t: f32) -> Rgb {
    let t = t.clamp(0.0, 1.0);
    std::array::from_fn(|i| (f32::from(a[i]) + (f32::from(b[i]) - f32::from(a[i])) * t).round() as u8)
}

/// How much of the pixel at `(x, y)` lies in a rectangle with rounded
/// corners.
fn inside(x: i32, y: i32, [left, top, w, h]: [f32; 4], r: f32) -> f32 {
    if r < 0.5 {
        // Square: the exact share of the pixel.
        let share = |p: i32, from: f32, long: f32| ((p as f32 + 1.0).min(from + long) - (p as f32).max(from)).clamp(0.0, 1.0);
        return share(x, left, w) * share(y, top, h);
    }
    let r = r.min(w / 2.0).min(h / 2.0);
    let (px, py) = (x as f32 + 0.5 - (left + w / 2.0), y as f32 + 0.5 - (top + h / 2.0));
    let (qx, qy) = (px.abs() - (w / 2.0 - r), py.abs() - (h / 2.0 - r));
    let out = qx.max(0.0).hypot(qy.max(0.0)) + qx.max(qy).min(0.0) - r;
    (0.5 - out).clamp(0.0, 1.0)
}

impl Canvas {
    fn fill(&mut self, at: [f32; 4], r: f32, alpha: f32, color: impl Fn(f32, f32) -> Rgb) {
        let [left, top, w, h] = at;
        if w <= 0.0 || h <= 0.0 {
            return;
        }
        for y in top.floor() as i32..(top + h).ceil() as i32 {
            for x in left.floor() as i32..(left + w).ceil() as i32 {
                let cover = inside(x, y, at, r);
                if cover > 0.0 {
                    let (u, v) = ((x as f32 + 0.5 - left) / w, (y as f32 + 0.5 - top) / h);
                    self.put(x, y, color(u, v), alpha * cover);
                }
            }
        }
    }

    /// A filled rectangle `[left, top, width, height]` with corners of
    /// radius `r`. Where it covers whole pixels they are blended a row at a
    /// time: a card of the menu is millions of them at 4K.
    pub fn rect(&mut self, at: [f32; 4], r: f32, color: Rgb, alpha: f32) {
        let [left, top, w, h] = at;
        if w <= 0.0 || h <= 0.0 || alpha <= 0.0 {
            return;
        }
        let r = if r < 0.5 { 0.0 } else { r.min(w / 2.0).min(h / 2.0) };
        let (x0, x1) = (left.ceil() as i32, (left + w).floor() as i32);
        let (y0, y1) = ((top + r).ceil() as i32, (top + h - r).floor() as i32);
        for y in top.floor() as i32..(top + h).ceil() as i32 {
            let whole = y >= y0 && y < y1 && x0 < x1;
            if whole {
                self.span(x0, x1, y, color, alpha);
            }
            for x in left.floor() as i32..(left + w).ceil() as i32 {
                if whole && x >= x0 && x < x1 {
                    continue;
                }
                let cover = inside(x, y, at, r);
                if cover > 0.0 {
                    self.put(x, y, color, alpha * cover);
                }
            }
        }
    }

    /// `color` at `alpha` over the pixels `x0..x1` of row `y`. Neighbours
    /// are mostly alike, and what one became the next alike becomes too.
    fn span(&mut self, x0: i32, x1: i32, y: i32, color: Rgb, alpha: f32) {
        let (x0, x1) = (x0.max(0) as usize, x1.clamp(0, self.w as i32) as usize);
        if y < 0 || y >= self.h as i32 || x0 >= x1 {
            return;
        }
        let a = alpha.min(1.0);
        let over = |p: [u8; 4]| -> [u8; 4] {
            std::array::from_fn(|i| {
                let c = if i < 3 { f32::from(color[i]) } else { 255.0 };
                (c * a + f32::from(p[i]) * (1.0 - a)).round() as u8
            })
        };
        let row = y as usize * self.w as usize;
        let (mut last, mut out) = ([0u8; 4], over([0; 4]));
        for p in self.px[(row + x0) * 4..(row + x1) * 4].chunks_exact_mut(4) {
            let now = [p[0], p[1], p[2], p[3]];
            if now != last {
                (last, out) = (now, over(now));
            }
            p.copy_from_slice(&out);
        }
    }

    /// The edge of a rectangle with rounded corners: a line `thick` pixels
    /// wide just inside it.
    pub fn edge(&mut self, at: [f32; 4], r: f32, thick: f32, color: Rgb, alpha: f32) {
        let [left, top, w, h] = at;
        let within = [left + thick, top + thick, w - 2.0 * thick, h - 2.0 * thick];
        let band = r.max(thick).ceil() as i32 + 1;
        let (x0, x1) = (left.floor() as i32, (left + w).ceil() as i32);
        let (y0, y1) = (top.floor() as i32, (top + h).ceil() as i32);
        for y in y0..y1 {
            let side = y >= y0 + band && y < y1 - band;
            let mut x = x0;
            while x < x1 {
                if side && x == x0 + band && x1 - band > x {
                    x = x1 - band;
                }
                let ring = inside(x, y, at, r) - inside(x, y, within, (r - thick).max(0.0));
                self.put(x, y, color, alpha * ring.max(0.0));
                x += 1;
            }
        }
    }

    /// A line from `a` to `b`, `thick` pixels, with round ends.
    pub fn line(&mut self, (ax, ay): (f32, f32), (bx, by): (f32, f32), thick: f32, color: Rgb) {
        let (dx, dy) = (bx - ax, by - ay);
        let long = (dx * dx + dy * dy).max(1e-6);
        let r = thick / 2.0;
        for y in (ay.min(by) - r).floor() as i32 - 1..=(ay.max(by) + r).ceil() as i32 {
            for x in (ax.min(bx) - r).floor() as i32 - 1..=(ax.max(bx) + r).ceil() as i32 {
                let (px, py) = (x as f32 + 0.5 - ax, y as f32 + 0.5 - ay);
                let t = ((px * dx + py * dy) / long).clamp(0.0, 1.0);
                let d = (px - t * dx).hypot(py - t * dy) - r;
                self.put(x, y, color, (0.5 - d).clamp(0.0, 1.0));
            }
        }
    }

    /// An arrow head pointing right or left, its middle at `(x, y)`, `high`
    /// pixels.
    pub fn chevron(&mut self, (x, y): (f32, f32), high: f32, right: bool, color: Rgb) {
        let w = high * if right { 0.25 } else { -0.25 };
        let thick = (high * 0.14).max(1.3);
        self.line((x - w, y - high / 2.0), (x + w, y), thick, color);
        self.line((x + w, y), (x - w, y + high / 2.0), thick, color);
    }

    /// The same in the Vice Sunset.
    pub fn sunset(&mut self, at: [f32; 4], r: f32, along: Along) {
        self.fill(at, r, 1.0, |u, v| mix(AMBER, PINK, if along == Along::Across { u } else { v }));
    }

    /// The panel's ground over the whole picture: the colour chosen in the
    /// menu, as solid as chosen there, with a fine edge.
    pub fn glass(&mut self, r: f32) {
        let ground = super::super::panels::background();
        let strength = super::super::panels::ground();
        let at = [0.0, 0.0, self.w as f32, self.h as f32];
        self.fill(at, r, strength, |u, v| {
            std::array::from_fn(|i| {
                let top = ground[0][i] + (ground[1][i] - ground[0][i]) * u;
                let bottom = ground[2][i] + (ground[3][i] - ground[2][i]) * u;
                (top + (bottom - top) * v).round() as u8
            })
        });
        // The edge: a pixel of it, along the corners too.
        let within = [1.0, 1.0, self.w as f32 - 2.0, self.h as f32 - 2.0];
        for y in 0..self.h as i32 {
            for x in 0..self.w as i32 {
                // (Only the pixels that can touch it.)
                if x as f32 > r + 1.0 && (x as f32) < self.w as f32 - r - 2.0 && y > 0 && y < self.h as i32 - 1 {
                    continue;
                }
                let ring = inside(x, y, at, r) - inside(x, y, within, r - 1.0);
                self.put(x, y, INPUT_BORDER, 0.75 * ring.max(0.0));
            }
        }
    }

    /// A light: a dot with a faint glow.
    pub fn led(&mut self, cx: f32, cy: f32, r: f32, color: Rgb) {
        let reach = r * 2.1;
        for y in (cy - reach).floor() as i32..=(cy + reach).ceil() as i32 {
            for x in (cx - reach).floor() as i32..=(cx + reach).ceil() as i32 {
                let d = (x as f32 + 0.5 - cx).hypot(y as f32 + 0.5 - cy);
                let core = (r + 0.5 - d).clamp(0.0, 1.0);
                let glow = (1.0 - (d - r).max(0.0) / (reach - r)).clamp(0.0, 1.0);
                self.put(x, y, color, core.max(glow * glow * 0.28));
            }
        }
    }

    /// A line through `ys` (one a pixel column from `left` on, none where
    /// there is nothing), `thick` pixels, in the colour `color` gives a
    /// column, with a wash of it down to `bottom`.
    pub fn trace(&mut self, left: i32, ys: &[Option<f32>], thick: f32, bottom: f32, color: impl Fn(usize) -> Rgb) {
        for (i, y) in ys.iter().enumerate() {
            let Some(y) = *y else { continue };
            let x = left + i as i32;
            // From halfway to the column before to halfway to the one after.
            let half = |n: Option<&Option<f32>>| n.copied().flatten().map_or(y, |n| (n + y) / 2.0);
            let before = half(i.checked_sub(1).and_then(|b| ys.get(b)));
            let after = half(ys.get(i + 1));
            let from = y.min(before).min(after) - thick / 2.0;
            let to = y.max(before).max(after) + thick / 2.0;
            let c = color(i);
            for row in from.floor() as i32..to.ceil() as i32 {
                let cover = ((row as f32 + 1.0).min(to) - (row as f32).max(from)).clamp(0.0, 1.0);
                self.put(x, row, c, cover);
            }
            for row in to.ceil() as i32..bottom.round() as i32 {
                self.put(x, row, c, 0.10);
            }
        }
    }

    /// A dashed line across from `left` for `w` pixels, in the row of `y`.
    pub fn dashes(&mut self, left: f32, w: f32, y: f32, color: Rgb, alpha: f32) {
        for i in 0..w.round() as i32 {
            if i % 10 < 6 {
                self.put(left.round() as i32 + i, y.round() as i32, color, alpha);
            }
        }
    }

    /// A meter: its track, `parts` laid on it from the left (shares of the
    /// whole, each with its colour, a gap of the ground between them) and a
    /// light mark at `mark`.
    pub fn meter(&mut self, [left, top, w, h]: [f32; 4], parts: &[(f32, Rgb)], mark: Option<f32>) {
        let r = h / 2.0;
        let gap = if parts.len() > 1 { (h / 5.0).clamp(1.0, 2.0) } else { 0.0 };
        self.rect([left, top, w, h], r, INPUT_BORDER, 0.60);
        let mut at = 0.0f32;
        for &(share, color) in parts {
            let from = left + w * at.clamp(0.0, 1.0);
            at += share.max(0.0);
            let to = left + w * at.clamp(0.0, 1.0);
            let long = to - from - gap;
            if long > 0.3 {
                let r = if parts.len() > 1 { 0.0 } else { r };
                self.rect([from, top, long, h], r, color, 0.95);
            }
        }
        if let Some(mark) = mark {
            let x = left + w * mark.clamp(0.0, 1.0);
            let thick = (h / 3.0).clamp(1.0, 2.0);
            self.rect([x.round() - thick, top - h * 0.45, thick, h * 1.9], 0.0, TEXT_PRIMARY, 0.85);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_square_fill_covers_whole_pixels_and_shares_of_the_edge_ones() {
        let at = [1.0, 1.0, 2.5, 1.0];
        assert_eq!(inside(1, 1, at, 0.0), 1.0);
        assert_eq!(inside(3, 1, at, 0.0), 0.5);
        assert_eq!(inside(4, 1, at, 0.0), 0.0);
        assert_eq!(inside(1, 0, at, 0.0), 0.0);
    }

    #[test]
    fn rounded_corners_are_clear_and_the_middle_is_whole() {
        let at = [0.0, 0.0, 40.0, 20.0];
        assert_eq!(inside(0, 0, at, 8.0), 0.0);
        assert_eq!(inside(20, 10, at, 8.0), 1.0);
        assert_eq!(inside(20, 0, at, 8.0), 1.0, "straight edge");
    }

    #[test]
    fn the_sunset_runs_from_amber_to_pink() {
        let mut c = Canvas::new(200, 2);
        c.sunset([0.0, 0.0, 200.0, 2.0], 0.0, Along::Across);
        let near = |a: &[u8], b: Rgb| (0..3).all(|i| a[i].abs_diff(b[i]) <= 2);
        assert!(near(&c.px[..4], AMBER));
        assert!(near(&c.px[199 * 4..200 * 4], PINK));
    }
}
