// The one-line panel; its first form was the Workbench's author's own, ported from their panels
// for VIctory and Darner. Redrawn for Legend[FAC]: a glass capsule with a Vice Sunset edge.
//! The small performance panel: one line. The edge at its left is the signature; the rest is the
//! rate, the frame time, the 1 % low and whether anything was left out.

use super::super::panels::{self, Part};
use super::canvas::{Align, Canvas, Face, width};
use super::figures::Figures;
use super::glass::{Along, CYAN, INPUT_BORDER, LED_ERR, LED_OK, Rgb, TEXT_MUTED, TEXT_PRIMARY, TEXT_SECONDARY};
use super::scale;

const HIGH: f32 = 25.0;
/// The figures' size and their labels'.
const FIGURE: f32 = 14.0;
const LABEL: f32 = 10.0;

/// A piece of the line: a text, or a line between two groups.
enum Piece {
    Figure(String, Rgb),
    Label(&'static str, Rgb),
    Between,
    Light(Rgb),
}

fn pieces(f: &Figures) -> Vec<Piece> {
    let rate = |fps: f32| if fps > 0.0 { format!("{fps:.0}") } else { "--".to_owned() };
    let mut line = vec![Piece::Label("LEGEND", TEXT_MUTED), Piece::Between, Piece::Figure(rate(f.fps), TEXT_PRIMARY)];
    match f.screen_fps {
        Some(shown) => {
            line.push(Piece::Label("->", TEXT_MUTED));
            line.push(Piece::Figure(rate(shown), TEXT_PRIMARY));
            line.push(Piece::Label("FG", CYAN));
        }
        None => line.push(Piece::Label("FPS", CYAN)),
    }
    if panels::shows(Part::SmallDetail) {
        if f.fps > 0.0 {
            line.push(Piece::Between);
            line.push(Piece::Figure(format!("{:.1}", f.frame_ms), TEXT_SECONDARY));
            line.push(Piece::Label("ms", TEXT_MUTED));
        }
        if let Some(minute) = f.minute {
            line.push(Piece::Between);
            line.push(Piece::Label("1%", TEXT_MUTED));
            line.push(Piece::Figure(rate(1000.0 / minute.low1), TEXT_SECONDARY));
        }
    }
    line.push(Piece::Between);
    line.push(Piece::Light(if f.drops == 0 { LED_OK } else { LED_ERR }));
    line.push(Piece::Figure(f.drops.to_string(), if f.drops == 0 { TEXT_SECONDARY } else { LED_ERR }));
    line.push(Piece::Label("drops", TEXT_MUTED));
    line
}

pub(super) fn paint(f: &Figures, height: u32) -> Canvas {
    let k = scale(height) * panels::scale();
    let line = pieces(f);
    // Where each piece starts, in reference units from the left.
    let mut x = 11.0;
    let places: Vec<f32> = line
        .iter()
        .enumerate()
        .map(|(i, piece)| {
            let at = x;
            let own = match piece {
                Piece::Figure(t, _) => width(FIGURE * k, Face::Regular, t) / k,
                Piece::Label(t, _) => width(LABEL * k, Face::Regular, t) / k,
                Piece::Between => 0.0,
                Piece::Light(_) => 5.0,
            };
            let next_to_line = matches!(piece, Piece::Between) || matches!(line.get(i + 1), Some(Piece::Between));
            x += own + if next_to_line { 7.0 } else { 3.5 };
            at
        })
        .collect();
    let mut c = Canvas::new(((x + 6.0) * k).ceil() as u32, (HIGH * k).ceil() as u32);
    let (w, h) = (c.w as f32, c.h as f32);
    c.glass(5.0 * k);
    // The signature: a fine edge down the left, inside the rounded corners.
    c.sunset([(2.0 * k).round(), 5.0 * k, (2.0 * k).max(2.0), h - 10.0 * k], k, Along::Down);
    let base = HIGH * 0.5 * k + FIGURE * k * 0.35;
    for (piece, at) in line.iter().zip(places) {
        let x = at * k;
        match piece {
            Piece::Figure(t, color) => c.text(x, base, FIGURE * k, Face::Regular, *color, Align::Left, t),
            Piece::Label(t, color) => c.text(x, base, LABEL * k, Face::Regular, *color, Align::Left, t),
            Piece::Between => {
                c.rect([x.round(), 7.0 * k, 1.0, h - 14.0 * k], 0.0, INPUT_BORDER, 0.9);
                0.0
            }
            Piece::Light(color) => {
                c.led(x + 2.5 * k, h * 0.5, 2.3 * k, *color);
                0.0
            }
        };
    }
    debug_assert!(w > 0.0);
    c
}
