// Ported from the author's own panels for VIctory and Darner (their `hud.rs`): the palette.
//! What a painted panel is drawn from: the figures of the moment ([`Snapshot`]) and the palette.

/// The figures a painted panel is drawn from, taken every half second.
#[derive(Clone)]
pub(super) struct Snapshot {
    /// The title's frame rate, its frame time and the 1 % low's rate.
    pub(super) fps: f64,
    pub(super) frame_ms: f64,
    pub(super) low1_fps: f64,
    /// Frame generation: frames shown for each of the title's (0: off), and whether it is AMD's.
    pub(super) generation: (u32, bool),
    /// The frames a second the screen shows (generated ones included).
    pub(super) screen_fps: f64,
    /// Whether any frame counts yet (until then the figures show "--").
    pub(super) counted: bool,
    pub(super) height: u32,
}

// Legend Workbench palette (sRGB 0..255), harmonized with the Launcher & C64/Amiga theme.
pub(super) const O_WHITE: [u8; 3] = [235, 241, 255];
pub(super) const O_LABEL: [u8; 3] = [150, 165, 203];
pub(super) const O_CYAN: [u8; 3] = [111, 211, 255];
pub(super) const O_AMBER: [u8; 3] = [242, 159, 61];
pub(super) const O_GREEN: [u8; 3] = [61, 214, 140];
pub(super) const O_RED: [u8; 3] = [242, 95, 92];
pub(super) const O_DIVIDER: [u8; 3] = [70, 86, 142];
pub(super) const O_BORDER: [u8; 3] = [53, 66, 117];
