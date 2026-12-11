//! The small performance panel: sleek Legend Workbench telemetry strip with live
//! FPS LED, C64 Cyan / Amiga Amber accents, vertical dividers, and color-coded 1% lows.

use super::super::panels::{self, Part};
use super::canvas::{Align, Canvas};
use super::paint::{O_AMBER, O_BORDER, O_CYAN, O_DIVIDER, O_GREEN, O_LABEL, O_RED, O_WHITE, Snapshot};

/// The reference's height: layouts are drawn for a screen of this many pixels and scaled to the
/// screen's own.
const REF_H: f32 = 941.0;

/// Reference units to pixels for a screen `height` high.
pub(super) fn scale(height: u32) -> f32 {
    (height as f32 / REF_H).max(0.5)
}

fn fps_led_color(fps: f64) -> [u8; 3] {
    if fps >= 58.0 {
        O_GREEN
    } else if fps >= 30.0 {
        O_AMBER
    } else {
        O_RED
    }
}

fn low1_color(low1_fps: f64) -> [u8; 3] {
    if low1_fps >= 55.0 {
        O_GREEN
    } else if low1_fps >= 30.0 {
        O_AMBER
    } else {
        O_RED
    }
}

/// The small panel: sleek Legend telemetry bar with live status LED, subtle dividers,
/// and top Cyan -> Amber copperbar accent.
pub(super) fn paint(s: &Snapshot, height: u32) -> Canvas {
    let k = scale(height) * panels::scale();
    // Each entry: (text, weight, color, draw_divider_before).
    let mut parts: Vec<(String, i32, [u8; 3], bool)> = vec![
        (format!("{:.0}", s.fps), 600, O_WHITE, false),
        ("FPS".into(), 400, O_CYAN, false),
    ];
    if s.generation.0 > 1 {
        parts.push(("FG".into(), 400, O_LABEL, true));
        parts.push((format!("{:.0}", s.screen_fps), 600, O_AMBER, false));
    }
    if panels::shows(Part::SmallDetail) {
        parts.push((format!("{:.1}", s.frame_ms), 600, O_WHITE, true));
        parts.push(("ms".into(), 400, O_LABEL, false));
        if s.counted {
            parts.push(("1%".into(), 400, O_LABEL, true));
            parts.push((format!("{:.0}", s.low1_fps), 600, low1_color(s.low1_fps), false));
        }
    }

    let size = 17.0;
    let pad_x = 13.0;
    let top_accent = 2.0;
    let box_h = 36.0;
    let h = (box_h * k).ceil() as u32;
    let mut c = Canvas::new((1400.0 * k).ceil() as u32, h);
    c.k = k;

    // Live status LED on the far left (green >= 58, amber >= 30, coral-red < 30).
    let led_x = pad_x + 4.5;
    let led_y = top_accent + (box_h - top_accent) * 0.5;
    c.dot(led_x * k, led_y * k, 3.6 * k, fps_led_color(s.fps));

    let mut x = pad_x + 16.0;
    for (i, (t, weight, colour, divider)) in parts.iter().enumerate() {
        if *divider {
            x += 10.0;
            c.vline(
                x * k,
                (top_accent + 8.0) * k,
                (box_h - 8.0) * k,
                O_DIVIDER,
                0.70,
            );
            x += 11.0;
        } else if i > 0 {
            x += 5.5;
        }

        let (drawn, lift) = if *weight >= 600 {
            (size * super::canvas::FIGURES, 1.4)
        } else {
            (size, 0.0)
        };
        let mid = top_accent + (box_h - top_accent) * 0.5 - lift;
        x += c.text(
            x * k,
            (mid - drawn * 0.62) * k,
            size * k,
            *weight,
            *colour,
            1.0,
            Align::Left,
            t,
        ) / k;
    }

    let w = (((x + pad_x) * k).ceil() as u32).min(c.w);
    let mut out = Canvas::new(w, h);
    out.k = k;
    for row in 0..h {
        let from = (row * c.w * 4) as usize;
        let to = (row * w * 4) as usize;
        out.px[to..to + (w * 4) as usize].copy_from_slice(&c.px[from..from + (w * 4) as usize]);
    }
    out
}

/// Paints the crisp 2px Amiga Copperbar top accent (C64 Cyan -> Amiga Amber) and subtle
/// 1px steel bevel frame over the shaded telemetry bar.
pub(super) fn decorate_frame(px: &mut [u8], w: u32, h: u32, scale_k: f32) {
    if w < 4 || h < 4 {
        return;
    }
    let top_bar_h = (2.0 * scale_k).round().clamp(1.0, 4.0) as u32;
    let put_over = |buf: &mut [u8], x: u32, y: u32, [r, g, b]: [u8; 3], alpha: f32| {
        let idx = ((y * w + x) * 4) as usize;
        let keep = 1.0 - alpha;
        buf[idx] = (f32::from(r) * alpha + f32::from(buf[idx]) * keep).round() as u8;
        buf[idx + 1] = (f32::from(g) * alpha + f32::from(buf[idx + 1]) * keep).round() as u8;
        buf[idx + 2] = (f32::from(b) * alpha + f32::from(buf[idx + 2]) * keep).round() as u8;
        buf[idx + 3] = (255.0 * alpha + f32::from(buf[idx + 3]) * keep).round() as u8;
    };

    // Subtle 1px dark-steel frame on left, right, and bottom edges.
    for x in 0..w {
        put_over(px, x, h - 1, O_BORDER, 0.80);
    }
    for y in top_bar_h..h {
        put_over(px, 0, y, O_BORDER, 0.72);
        put_over(px, w - 1, y, O_BORDER, 0.72);
    }

    // Crisp horizontal Cyan -> Amber copperbar accent across the top edge.
    let denom = (w - 1).max(1) as f32;
    for y in 0..top_bar_h.min(h) {
        let row_alpha = if y == 0 { 0.96 } else { 0.72 };
        for x in 0..w {
            let t = x as f32 / denom;
            let r = (f32::from(O_CYAN[0]) + (f32::from(O_AMBER[0]) - f32::from(O_CYAN[0])) * t) as u8;
            let g = (f32::from(O_CYAN[1]) + (f32::from(O_AMBER[1]) - f32::from(O_CYAN[1])) * t) as u8;
            let b = (f32::from(O_CYAN[2]) + (f32::from(O_AMBER[2]) - f32::from(O_CYAN[2])) * t) as u8;
            put_over(px, x, y, [r, g, b], row_alpha);
        }
    }
}
