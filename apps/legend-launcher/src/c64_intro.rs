// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! C64 prestart renderer and lightweight native Win32 GDI window (zero OpenGL /
//! D3D12 context, zero artificial wait), in step with the monitor's refresh.
//!
//! Clean-room Rust port of `c64_prestart_renderer.cpp` using embedded
//! `assets/intro/image.png` (768x544) and `assets/intro/font.prg` (2050 bytes).

use std::sync::Arc;
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::time::{Duration, Instant};

use anyhow::{Result, ensure};

use crate::config::{c64_hud_title, decode_png_rgba};
use crate::system_probe::CacheStats;

pub const WIDTH: usize = 768;
pub const HEIGHT: usize = 544;

const INTRO_IMAGE_PNG: &[u8] = include_bytes!("../assets/intro/image.png");
const INTRO_FONT_PRG: &[u8] = include_bytes!("../assets/intro/font.prg");
const _: () = assert!(INTRO_FONT_PRG.len() == 2050);

/// Six metallic shades cycling across the scroller (grayscale: BGRA == RGBA).
const METALLIC_COLORS: [u32; 6] = [
    0xFF4A_4A4A,
    0xFF7B_7B7B,
    0xFFB2_B2B2,
    0xFFFF_FFFF,
    0xFFB2_B2B2,
    0xFF7B_7B7B,
];

/// Runs through the scroller once, before the first status text, wherever the
/// intro is open anyway (preview and cold start). Always English.
const GREETING: &str =
    "SPECIAL THANKS FOR SUPPORT TO MAYA1988 AND NEROTHEHERO  GREETINGS TO DUDE01 AND ENZO";

/// Maps ASCII characters to the C64 charset screencode in `assets/intro/font.prg`.
///
/// `font.prg` stores a circled group emblem at screencode 48 (`'0'`), so `'O'` (15)
/// is used for digit zero — matching the reference renderer.
pub fn screen_code(c: char) -> usize {
    if c == '0' {
        return 15;
    }
    let up = c.to_ascii_uppercase();
    if (' '..='_').contains(&up) {
        (up as usize) & 63
    } else {
        32
    }
}

/// Decides whether the lightweight C64 prestart window should be displayed
/// during launch.
///
/// Strict zero-artificial-wait rule:
/// - Warm cache (`shaders/` populated AND `created-pipelines.bin` present) with no
///   prewarm request returns `false` -> direct launch with 0 ms overhead.
/// - Cold cache OR explicit prewarm returns `true` -> shown ONLY while boot/compile
///   work is active and closed immediately when the game window opens.
pub fn should_show_cold_intro(cache: &CacheStats, prewarm_requested: bool) -> bool {
    prewarm_requested || !cache.is_warm()
}

/// Parsed live progress update from `LegendRun.exe prewarm` stdout.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PrewarmUpdate {
    pub scroller: Option<String>,
    pub sub_hud: Option<String>,
    pub progress_permille: Option<u32>,
}

/// Parses `PREWARM_INIT` / `PREWARM_SCAN` / `PREWARM` / `PREWARM_DONE` stdout lines
/// emitted by `LegendRun.exe prewarm` into live C64 HUD + progress bar updates.
pub fn parse_prewarm_line(line: &str) -> Option<PrewarmUpdate> {
    let trimmed = line.trim();
    if trimmed == "PREWARM_INIT" {
        return Some(PrewarmUpdate {
            scroller: Some("INITIALIZING HOST D3D12 DEVICE  CHECKING SHADER CACHE  ESC TO CANCEL".to_owned()),
            sub_hud: Some("INITIALIZING D3D12 HOST...".to_owned()),
            progress_permille: Some(1),
        });
    }
    if let Some(rest) = trimmed.strip_prefix("PREWARM_SCAN ") {
        let total = rest.trim().parse::<u64>().ok()?;
        return Some(PrewarmUpdate {
            scroller: Some(format!(
                "COMPILING {total} RDNA 2 SHADERS TO SM 6.6 DXIL  ONE TIME COLD START  ESC TO CANCEL"
            )),
            sub_hud: Some(format!("SHADERS  0 / {total}  0 PCT")),
            progress_permille: Some(1),
        });
    }
    if let Some(rest) = trimmed.strip_prefix("PREWARM ") {
        let mut parts = rest.split_whitespace();
        let done = parts.next()?.parse::<u64>().ok()?;
        let total = parts.next()?.parse::<u64>().ok()?;
        if total == 0 {
            return None;
        }
        // Optional 3rd/4th = hits/misses, optional 5th = byte-weighted permille (1..=1000).
        let _hits = parts.next();
        let _misses = parts.next();
        let permille = parts
            .next()
            .and_then(|s| s.parse::<u32>().ok())
            .map(|p| p.clamp(1, 1000))
            .unwrap_or_else(|| ((done.saturating_mul(1000)) / total).clamp(1, 1000) as u32);
        let mut pct = (permille / 10).min(100);
        if done < total && pct == 100 {
            pct = 99;
        }
        return Some(PrewarmUpdate {
            scroller: None,
            sub_hud: Some(format!("SHADERS  {done} / {total}  {pct} PCT")),
            progress_permille: Some(permille),
        });
    }
    if let Some(rest) = trimmed.strip_prefix("PREWARM_DONE ") {
        let mut parts = rest.split_whitespace();
        let done = parts.next()?.parse::<u64>().ok()?;
        let total = parts.next()?.parse::<u64>().ok()?;
        return Some(PrewarmUpdate {
            scroller: Some("SHADER CACHE READY  LAUNCHING TITLE ENGINE  ZERO WAIT HANDOFF".to_owned()),
            sub_hud: Some(format!("SHADERS READY  {done} / {total}  100 PCT")),
            progress_permille: Some(1000),
        });
    }
    None
}

/// Parses a single `LegendRun.exe` log line into an uppercase C64 scroller status
/// message when a meaningful startup or compile milestone occurs.
pub fn status_from_log_line(line: &str) -> Option<String> {
    let trimmed = line.trim();
    if trimmed.is_empty() {
        return None;
    }
    if trimmed.contains("D3D12 device made") {
        return Some("D3D12 DEVICE READY  INITIALIZING SHADER PIPELINE".to_owned());
    }
    if trimmed.contains("creations in earlier runs are queued") {
        return Some("WARMING PIPELINE CACHE  COMPILING SAVED PSOS".to_owned());
    }
    if trimmed.contains("every queued one is made") {
        return Some("PIPELINES READY  HANDING OFF TO TITLE".to_owned());
    }
    if trimmed.contains("render phases are built") {
        return Some("RENDER PHASES BUILT  OPENING GAME WINDOW".to_owned());
    }
    if trimmed.starts_with("build ") || trimmed.starts_with("build\t") {
        return Some("LOADING TITLE BINARY  VERIFYING BUILD".to_owned());
    }
    if trimmed.starts_with("bound ") || trimmed.starts_with("bound\t") {
        return Some("BINDING XBOX SERIES HLE IMPORTS  PREPARING RUNTIME".to_owned());
    }
    if trimmed.contains("shader") && (trimmed.contains("translating") || trimmed.contains("compiled") || trimmed.contains("misses")) {
        return Some("COMPILING RDNA 2 SHADERS TO SM 6.6 DXIL  PLEASE WAIT".to_owned());
    }
    if trimmed.contains("pipeline") && (trimmed.contains("queued") || trimmed.contains("compiling") || trimmed.contains("warming")) {
        return Some("BUILDING DIRECT3D 12 PIPELINE STATE OBJECTS".to_owned());
    }
    None
}

/// Maps `LegendRun.exe run` boot milestones to smooth Stage-2 C64 copperbar
/// progress (`sub_hud`, `permille` in `1..=1000`, strictly zero ETA).
pub fn boot_progress_from_log_line(line: &str) -> Option<(&'static str, u32)> {
    let trimmed = line.trim();
    if trimmed.is_empty() {
        return None;
    }
    if trimmed.starts_with("build ") || trimmed.starts_with("build\t") {
        return Some(("LOADING TITLE BINARY  15 PCT", 150));
    }
    if trimmed.starts_with("bound ") || trimmed.starts_with("bound\t") {
        return Some(("BINDING XBOX SERIES HLE  35 PCT", 350));
    }
    if trimmed.contains("D3D12 device made") {
        return Some(("D3D12 DEVICE READY  55 PCT", 550));
    }
    if trimmed.contains("creations in earlier runs are queued") {
        return Some(("QUEUING PIPELINES  75 PCT", 750));
    }
    if trimmed.contains("every queued one is made") {
        return Some(("PIPELINES READY  95 PCT", 950));
    }
    if trimmed.contains("render phases are built") {
        return Some(("OPENING GAME WINDOW  99 PCT", 990));
    }
    None
}

/// CPU software renderer for the 768x544 C64 prestart screen.
///
/// Pixels are stored as `0xAARRGGBB` (`[B, G, R, A]` in little-endian memory)
/// for direct zero-copy blitting with Win32 `StretchDIBits`.
pub struct C64Renderer {
    background: Vec<u32>,
    frame: Vec<u32>,
    font: [[u16; 8]; 64],
    visible: [char; 21],
    fields: Vec<String>,
    current: Vec<char>,
    latest: String,
    next_field: usize,
    cursor: usize,
    emitted: u64,
}

impl C64Renderer {
    pub fn new() -> Result<Self> {
        let (w, h, rgba) = decode_png_rgba(INTRO_IMAGE_PNG)?;
        ensure!(
            w as usize == WIDTH && h as usize == HEIGHT,
            "unexpected intro PNG dimensions {w}x{h}, expected {WIDTH}x{HEIGHT}"
        );

        let mut background = Vec::with_capacity(WIDTH * HEIGHT);
        for px in rgba.chunks_exact(4) {
            // Convert RGBA8 -> Win32 BI_RGB BGRA (`0xAARRGGBB` in LE memory).
            background.push(u32::from_le_bytes([px[2], px[1], px[0], px[3]]));
        }

        let mut font = [[0u16; 8]; 64];
        for g in 0..64 {
            for y in 0..8 {
                let offset = 2 + g * 8 + y;
                font[g][y] = (u16::from(INTRO_FONT_PRG[offset]) << 8)
                    | u16::from(INTRO_FONT_PRG[offset + 1024]);
            }
        }

        let frame = background.clone();
        Ok(Self {
            background,
            frame,
            font,
            visible: [' '; 21],
            fields: Vec::new(),
            // The text in flight: a status update only changes what follows it.
            current: GREETING.chars().chain("  ".chars()).collect(),
            latest: String::new(),
            next_field: 0,
            cursor: 0,
            emitted: 0,
        })
    }

    /// Updates the scroller status text (fields separated by double spaces `"  "`).
    /// Changing the leading phase resets `next_field` after the field currently in flight.
    pub fn message(&mut self, status: &str) {
        if status == self.latest {
            return;
        }
        self.latest.clear();
        self.latest.push_str(status);

        let mut updated = Vec::new();
        let mut rest = status;
        while !rest.is_empty() {
            match rest.find("  ") {
                Some(end) => {
                    if end > 0 {
                        updated.push(rest[..end].to_owned());
                    }
                    rest = &rest[end + 2..];
                }
                None => {
                    updated.push(rest.to_owned());
                    break;
                }
            }
        }

        if !updated.is_empty()
            && (self.fields.is_empty() || self.fields.first() != updated.first())
        {
            self.next_field = 0;
        }
        self.fields = updated;
    }

    /// Renders the scroller `distance` pixels in, with the centered top HUD line.
    pub fn draw(&mut self, distance: u64, hud: &str) {
        self.draw_with_progress(distance, hud, "", 0);
    }

    /// Renders the scroller `distance` pixels in, with top HUD, optional prewarm status text,
    /// and a crisp retro C64/Amiga copperbar progress bar (`progress_permille` in `1..=1000`).
    pub fn draw_with_progress(
        &mut self,
        distance: u64,
        hud: &str,
        sub_hud: &str,
        progress_permille: u32,
    ) {
        // Characters are 32 pixels wide: so many have come in over the right edge.
        let chars = distance.div_ceil(32);
        while self.emitted < chars {
            if self.cursor >= self.current.len() {
                if self.fields.is_empty() {
                    self.current = vec![' '];
                } else {
                    let idx = self.next_field % self.fields.len();
                    self.next_field += 1;
                    let mut next = self.fields[idx].clone();
                    next.push_str("  ");
                    self.current = next.chars().collect();
                }
                self.cursor = 0;
            }
            let slot = (self.emitted as usize) % self.visible.len();
            self.visible[slot] = self.current[self.cursor];
            self.cursor += 1;
            self.emitted += 1;
        }

        const LEFT: usize = (WIDTH - 640) / 2;
        const TOP: usize = 489;
        // The shine moves on once every 4 pixels, so it keeps the scroller's speed.
        let shine = distance / 4;

        for y in 0..32 {
            let start = (TOP + y) * WIDTH + LEFT;
            self.frame[start..start + 640]
                .copy_from_slice(&self.background[start..start + 640]);
            for x in 0..640usize {
                let dx = distance + x as u64;
                if dx < 640 {
                    continue;
                }
                let pos = dx - 640;
                let glyph = screen_code(self.visible[((pos / 32) as usize) % self.visible.len()]);
                if (self.font[glyph][y / 4] & (0x8000u16 >> ((pos % 32) / 2))) != 0 {
                    let shade = (((x as u64 / 16 + shine) % 30) / 5) as usize;
                    self.frame[start + x] = METALLIC_COLORS[shade];
                }
            }
        }

        // Optional prewarm status line (y = 32..40) and retro copperbar progress bar (y = 48..60),
        // placed strictly inside the pure-black top C64 border (y = 0..79) so the artwork (y = 80..469)
        // and the "Federation Against Commercialization" bar are NEVER overlapped.
        self.frame[30 * WIDTH..64 * WIDTH]
            .copy_from_slice(&self.background[30 * WIDTH..64 * WIDTH]);
        if !sub_hud.is_empty() {
            let chars: Vec<char> = sub_hud.chars().take(WIDTH / 9).collect();
            let x_origin = (WIDTH - chars.len() * 9) / 2;
            for (i, &ch) in chars.iter().enumerate() {
                let glyph = screen_code(ch);
                for y in 0..8 {
                    for x in 0..8 {
                        if (self.font[glyph][y] & (0xC000u16 >> (2 * x))) != 0 {
                            self.frame[(32 + y) * WIDTH + x_origin + 9 * i + x] = 0xFF6F_D3FF;
                        }
                    }
                }
            }
        }
        if progress_permille > 0 {
            let bar_w = 640usize;
            let bar_x = LEFT;
            let bar_y = 48usize;
            let bar_h = 12usize;
            let inner_w = bar_w - 4;
            let fill_w = ((inner_w as u64 * u64::from(progress_permille.min(1000))) / 1000) as usize;
            for dy in 0..bar_h {
                let row = (bar_y + dy) * WIDTH + bar_x;
                for dx in 0..bar_w {
                    let is_border = dy == 0 || dy == bar_h - 1 || dx == 0 || dx == bar_w - 1;
                    let px = if is_border {
                        0xFF46_568E
                    } else if dx >= 2 && (dx - 2) < fill_w && dy >= 2 && dy < bar_h - 2 {
                        // Retro Amiga cyan -> amber horizontal gradient.
                        let t = (dx - 2) as f32 / inner_w.max(1) as f32;
                        let r = (0x6F as f32 + (0xF2 - 0x6F) as f32 * t) as u32;
                        let g = (0xD3 as f32 + (0x9F - 0xD3) as f32 * t) as u32;
                        let b = (0xFF as f32 + (0x3D - 0xFF) as f32 * t) as u32;
                        0xFF00_0000 | (r << 16) | (g << 8) | b
                    } else {
                        0xFF0D_1124
                    };
                    self.frame[row + dx] = px;
                }
            }
        }

        // Top HUD line at y = 12..20.
        self.frame[12 * WIDTH..20 * WIDTH]
            .copy_from_slice(&self.background[12 * WIDTH..20 * WIDTH]);
        let hud_chars: Vec<char> = hud.chars().take(WIDTH / 9).collect();
        let count = hud_chars.len();
        let x_origin = (WIDTH - count * 9) / 2;
        for (i, &ch) in hud_chars.iter().enumerate() {
            let glyph = screen_code(ch);
            for y in 0..8 {
                for x in 0..8 {
                    if (self.font[glyph][y] & (0xC000u16 >> (2 * x))) != 0 {
                        self.frame[(12 + y) * WIDTH + x_origin + 9 * i + x] = METALLIC_COLORS[1];
                    }
                }
            }
        }
    }

    pub fn pixels(&self) -> &[u32] {
        &self.frame
    }
}

/// Shared handle for driving an open Win32 GDI C64 Intro window from another thread.
#[derive(Clone)]
pub struct IntroHandle {
    stop: Arc<AtomicBool>,
    status: Arc<Mutex<String>>,
    sub_hud: Arc<Mutex<String>>,
    progress_permille: Arc<AtomicU32>,
}

impl IntroHandle {
    pub fn new(initial_status: impl Into<String>) -> Self {
        Self {
            stop: Arc::new(AtomicBool::new(false)),
            status: Arc::new(Mutex::new(initial_status.into())),
            sub_hud: Arc::new(Mutex::new(String::new())),
            progress_permille: Arc::new(AtomicU32::new(0)),
        }
    }

    pub fn set_status(&self, msg: impl Into<String>) {
        if let Ok(mut guard) = self.status.lock() {
            *guard = msg.into();
        }
    }

    pub fn set_sub_hud(&self, msg: impl Into<String>) {
        if let Ok(mut guard) = self.sub_hud.lock() {
            *guard = msg.into();
        }
    }

    pub fn set_progress_permille(&self, permille: u32) {
        self.progress_permille
            .store(permille.min(1000), Ordering::Relaxed);
    }

    /// Monotonically advances the copperbar within the active stage so
    /// concurrent updates never slide backward.
    pub fn advance_progress_permille(&self, permille: u32) {
        self.progress_permille
            .fetch_max(permille.min(1000), Ordering::Relaxed);
    }

    pub fn request_close(&self) {
        self.stop.store(true, Ordering::Relaxed);
    }

    pub fn is_closed(&self) -> bool {
        self.stop.load(Ordering::Relaxed)
    }

    fn current_status(&self) -> String {
        self.status
            .lock()
            .map(|g| g.clone())
            .unwrap_or_default()
    }

    fn current_sub_hud(&self) -> String {
        self.sub_hud
            .lock()
            .map(|g| g.clone())
            .unwrap_or_default()
    }

    fn current_progress_permille(&self) -> u32 {
        self.progress_permille.load(Ordering::Relaxed)
    }
}

/// Refreshes of the monitor for one picture of the intro, so that each stays up equally long:
/// 50 to 75 pictures a second at the usual rates. 0 and 1 stand for a rate not known: 60.
fn vsync_divisor(hz: u32) -> u32 {
    let hz = if hz <= 1 { 60 } else { hz };
    (hz.saturating_add(30) / 60).max(1)
}

/// A picture's time where the desktop gives no beat to wait for.
const WITHOUT_VSYNC: Duration = Duration::from_millis(16);
/// No monitor refreshes as fast as this: a shorter wait was none.
const NO_WAIT: Duration = Duration::from_millis(1);
/// So many of them one after the other, and the timer takes over.
const TOO_EARLY: u32 = 8;

/// Counts the desktop's pictures and says which of them the intro draws for.
struct Raster {
    divisor: u32,
    since_drawn: u32,
    last: Option<Instant>,
    early: u32,
}

#[derive(Debug, PartialEq, Eq)]
struct Beat {
    draw: bool,
    /// The desktop did not hold us up: sleep, else the loop would take a whole core.
    sleep: bool,
}

impl Raster {
    fn new(hz: u32) -> Raster {
        Raster { divisor: vsync_divisor(hz), since_drawn: 0, last: None, early: 0 }
    }

    /// The desktop's picture is out (`waited`), or there is none to wait for.
    fn beat(&mut self, waited: bool, now: Instant) -> Beat {
        let too_early = self.last.is_some_and(|last| now.duration_since(last) < NO_WAIT);
        self.last = Some(now);
        self.early = if too_early { self.early.saturating_add(1) } else { 0 };
        let sleep = !waited || self.early >= TOO_EARLY;
        self.since_drawn += 1;
        let draw = sleep || self.since_drawn >= self.divisor;
        if draw {
            self.since_drawn = 0;
        }
        Beat { draw, sleep }
    }

    fn slept(&mut self, now: Instant) {
        self.last = Some(now);
    }
}

/// The scroller's speed: 4 pixels a picture at 60 a second, on every monitor.
const PIXELS_PER_SECOND: f64 = 240.0;
/// A picture that took longer was a hang (the window being dragged, say): it does not make a jump.
const LONGEST_PICTURE: f64 = 0.050;
/// A picture's own time counts for so much of the next step, the ones before it for the rest:
/// the wait's end is off by a millisecond now and then, and the eye sees uneven steps.
const OWN_SHARE: f64 = 1.0 / 16.0;
/// So close to whole pixels a picture, and each gets exactly those: 59.94 Hz is 60 here.
const WHOLE_STEP: f64 = 0.01;

/// How far the scroller is: as fast as time goes, in steps as even as whole pixels can be.
struct Scroll {
    /// What a picture takes, the mean of the last ones (seconds).
    picture: f64,
    last: Option<Instant>,
    pixels: f64,
}

impl Scroll {
    /// For a monitor of `hz` that gets a picture every `divisor` refreshes.
    fn new(hz: u32, divisor: u32) -> Scroll {
        let hz = if hz <= 1 { 60 } else { hz };
        Scroll {
            picture: (f64::from(divisor) / f64::from(hz)).min(LONGEST_PICTURE),
            last: None,
            pixels: 0.0,
        }
    }

    /// The next picture is drawn `now`: the pixels the scroller is in by then.
    fn next(&mut self, now: Instant) -> u64 {
        if let Some(last) = self.last.replace(now) {
            let took = now.duration_since(last).as_secs_f64().min(LONGEST_PICTURE);
            self.picture += (took - self.picture) * OWN_SHARE;
        }
        let step = self.picture * PIXELS_PER_SECOND;
        let whole = step.round();
        self.pixels += if (step - whole).abs() <= whole * WHOLE_STEP { whole } else { step };
        self.pixels as u64
    }
}

/// The monitor's refresh rate as Windows says it, 60 if it does not.
#[cfg(windows)]
fn monitor_hz() -> u32 {
    use windows_sys::Win32::Graphics::Gdi::{DEVMODEW, ENUM_CURRENT_SETTINGS, EnumDisplaySettingsW};
    // SAFETY: a plain structure of numbers, its size set, filled by the call.
    unsafe {
        let mut mode: DEVMODEW = std::mem::zeroed();
        mode.dmSize = std::mem::size_of::<DEVMODEW>() as u16;
        match EnumDisplaySettingsW(std::ptr::null(), ENUM_CURRENT_SETTINGS, &mut mode) {
            0 => 60,
            _ if mode.dmDisplayFrequency <= 1 => 60,
            _ => mode.dmDisplayFrequency,
        }
    }
}

/// Launches the preview C64 Intro window on its own lightweight thread.
/// Clicking anywhere, pressing Esc/Space/Enter, or closing the window exits immediately.
pub fn spawn_preview_window(active_flag: Arc<AtomicBool>) {
    if active_flag.swap(true, Ordering::AcqRel) {
        return;
    }
    std::thread::spawn(move || {
        let handle = IntroHandle::new(
            "LEGEND COMPATIBILITY LAYER  RDNA 2 TO SM 6.6 DXIL  COLD CACHE PRESTART PREVIEW  PRESS ESC OR CLICK TO CLOSE",
        );
        let hud = c64_hud_title();
        let _ = run_native_gdi_window(&handle, &hud, true);
        active_flag.store(false, Ordering::Release);
    });
}

/// Runs the native Win32 GDI C64 Intro window on the current thread until
/// `handle.request_close()` is called or the user closes it.
#[cfg(windows)]
pub fn run_native_gdi_window(
    handle: &IntroHandle,
    hud_title: &str,
    close_on_click: bool,
) -> Result<()> {
    use std::ffi::c_void;
    use std::sync::Once;
    use windows_sys::Win32::Foundation::{HWND, LPARAM, LRESULT, RECT, WPARAM};
    use windows_sys::Win32::Graphics::Dwm::DwmFlush;
    use windows_sys::Win32::Graphics::Gdi::{
        BI_RGB, BITMAPINFO, BITMAPINFOHEADER, BeginPaint, DIB_RGB_COLORS, EndPaint, GetDC,
        PAINTSTRUCT, ReleaseDC, SRCCOPY, StretchDIBits,
    };
    use windows_sys::Win32::System::LibraryLoader::GetModuleHandleW;
    use windows_sys::Win32::UI::Input::KeyboardAndMouse::{VK_ESCAPE, VK_RETURN, VK_SPACE};
    use windows_sys::Win32::UI::WindowsAndMessaging::{
        AdjustWindowRectEx, CS_HREDRAW, CS_OWNDC, CS_VREDRAW, CreateWindowExW, DefWindowProcW,
        DestroyWindow, DispatchMessageW, GWLP_USERDATA, GetClientRect, GetSystemMetrics,
        GetWindowLongPtrW, IDC_ARROW, LoadCursorW, MSG, PM_REMOVE, PeekMessageW,
        RegisterClassExW, SM_CXSCREEN, SM_CYSCREEN, SW_SHOW, SetForegroundWindow,
        SetWindowLongPtrW, ShowWindow, TranslateMessage, WM_CLOSE, WM_DESTROY, WM_ERASEBKGND,
        WM_KEYDOWN, WM_LBUTTONDOWN, WM_NCCREATE, WM_PAINT, WNDCLASSEXW, WS_CAPTION, WS_EX_APPWINDOW,
        WS_OVERLAPPED, WS_SYSMENU,
    };

    struct WindowState {
        renderer: C64Renderer,
        stop: Arc<AtomicBool>,
        close_on_click: bool,
    }

    unsafe extern "system" fn wnd_proc(
        hwnd: HWND,
        msg: u32,
        wparam: WPARAM,
        lparam: LPARAM,
    ) -> LRESULT {
        unsafe {
            match msg {
                WM_NCCREATE => {
                    let cs = lparam
                        as *const windows_sys::Win32::UI::WindowsAndMessaging::CREATESTRUCTW;
                    if !cs.is_null() {
                        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (*cs).lpCreateParams as isize);
                    }
                    DefWindowProcW(hwnd, msg, wparam, lparam)
                }
                WM_ERASEBKGND => 1,
                WM_PAINT => {
                    let mut ps: PAINTSTRUCT = std::mem::zeroed();
                    let hdc = BeginPaint(hwnd, &mut ps);
                    let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *const WindowState;
                    if !ptr.is_null() && !hdc.is_null() {
                        let st = &*ptr;
                        blit_frame(hwnd, hdc, st.renderer.pixels());
                    }
                    EndPaint(hwnd, &ps);
                    0
                }
                WM_KEYDOWN => {
                    let key = wparam as u16;
                    if key == VK_ESCAPE || key == VK_RETURN || key == VK_SPACE {
                        let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *const WindowState;
                        if !ptr.is_null() {
                            (*ptr).stop.store(true, Ordering::Relaxed);
                        }
                    }
                    0
                }
                WM_LBUTTONDOWN => {
                    let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *const WindowState;
                    if !ptr.is_null() && (*ptr).close_on_click {
                        (*ptr).stop.store(true, Ordering::Relaxed);
                    }
                    0
                }
                WM_CLOSE | WM_DESTROY => {
                    let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *const WindowState;
                    if !ptr.is_null() {
                        (*ptr).stop.store(true, Ordering::Relaxed);
                    }
                    0
                }
                _ => DefWindowProcW(hwnd, msg, wparam, lparam),
            }
        }
    }

    unsafe fn blit_frame(
        hwnd: HWND,
        hdc: windows_sys::Win32::Graphics::Gdi::HDC,
        pixels: &[u32],
    ) {
        let mut rect: RECT = unsafe { std::mem::zeroed() };
        unsafe { GetClientRect(hwnd, &mut rect) };
        let dst_w = (rect.right - rect.left).max(1);
        let dst_h = (rect.bottom - rect.top).max(1);
        let mut bmi: BITMAPINFO = unsafe { std::mem::zeroed() };
        bmi.bmiHeader = BITMAPINFOHEADER {
            biSize: std::mem::size_of::<BITMAPINFOHEADER>() as u32,
            biWidth: WIDTH as i32,
            biHeight: -(HEIGHT as i32), // Top-down DIB.
            biPlanes: 1,
            biBitCount: 32,
            biCompression: BI_RGB,
            biSizeImage: 0,
            biXPelsPerMeter: 0,
            biYPelsPerMeter: 0,
            biClrUsed: 0,
            biClrImportant: 0,
        };
        unsafe {
            StretchDIBits(
                hdc,
                0,
                0,
                dst_w,
                dst_h,
                0,
                0,
                WIDTH as i32,
                HEIGHT as i32,
                pixels.as_ptr().cast::<c_void>(),
                &bmi,
                DIB_RGB_COLORS,
                SRCCOPY,
            );
        }
    }

    let mut renderer = C64Renderer::new()?;
    renderer.message(&handle.current_status());
    renderer.draw(0, hud_title);

    let mut state = Box::new(WindowState {
        renderer,
        stop: handle.stop.clone(),
        close_on_click,
    });

    let class_name: Vec<u16> = "LegendC64PrestartClass\0".encode_utf16().collect();
    let title: Vec<u16> = format!("Legend · {hud_title}\0").encode_utf16().collect();

    // SAFETY: Standard Win32 module handle, class registration, and window creation.
    let hinstance = unsafe { GetModuleHandleW(std::ptr::null()) };
    static REGISTER_ONCE: Once = Once::new();
    REGISTER_ONCE.call_once(|| unsafe {
        let wc = WNDCLASSEXW {
            cbSize: std::mem::size_of::<WNDCLASSEXW>() as u32,
            style: CS_HREDRAW | CS_VREDRAW | CS_OWNDC,
            lpfnWndProc: Some(wnd_proc),
            cbClsExtra: 0,
            cbWndExtra: 0,
            hInstance: hinstance,
            hIcon: std::ptr::null_mut(),
            hCursor: LoadCursorW(std::ptr::null_mut(), IDC_ARROW),
            hbrBackground: std::ptr::null_mut(),
            lpszMenuName: std::ptr::null(),
            lpszClassName: class_name.as_ptr(),
            hIconSm: std::ptr::null_mut(),
        };
        RegisterClassExW(&wc);
    });

    let screen_w = unsafe { GetSystemMetrics(SM_CXSCREEN) };
    let screen_h = unsafe { GetSystemMetrics(SM_CYSCREEN) };
    let (client_w, client_h) = crate::theme::compute_c64_intro_size(screen_w, screen_h);

    let style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    let ex_style = WS_EX_APPWINDOW;
    let mut rect = RECT {
        left: 0,
        top: 0,
        right: client_w,
        bottom: client_h,
    };
    unsafe { AdjustWindowRectEx(&mut rect, style, 0, ex_style) };
    let win_w = rect.right - rect.left;
    let win_h = rect.bottom - rect.top;
    let pos_x = ((screen_w - win_w) / 2).max(0);
    let pos_y = ((screen_h - win_h) / 2).max(0);

    let state_ptr: *mut WindowState = &mut *state;
    let hwnd = unsafe {
        CreateWindowExW(
            ex_style,
            class_name.as_ptr(),
            title.as_ptr(),
            style,
            pos_x,
            pos_y,
            win_w,
            win_h,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            hinstance,
            state_ptr.cast::<c_void>(),
        )
    };
    ensure!(!hwnd.is_null(), "failed to create Win32 C64 intro window");

    unsafe {
        ShowWindow(hwnd, SW_SHOW);
        SetForegroundWindow(hwnd);
    }

    let take_messages = || {
        let mut msg: MSG = unsafe { std::mem::zeroed() };
        while unsafe { PeekMessageW(&mut msg, hwnd, 0, 0, PM_REMOVE) } != 0 {
            unsafe {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    };
    let hz = monitor_hz();
    let mut raster = Raster::new(hz);
    let mut scroll = Scroll::new(hz, raster.divisor);

    while !handle.is_closed() {
        take_messages();
        if handle.is_closed() {
            break;
        }
        // Sleeps until the desktop's next picture.
        let waited = unsafe { DwmFlush() } >= 0;
        let beat = raster.beat(waited, Instant::now());
        if beat.sleep {
            std::thread::sleep(WITHOUT_VSYNC);
            raster.slept(Instant::now());
        }
        take_messages();
        if handle.is_closed() {
            break;
        }

        // A step with every picture: no jump, no picture twice, and the same speed at every rate.
        if beat.draw {
            let distance = scroll.next(Instant::now());
            let status = handle.current_status();
            let sub_hud = handle.current_sub_hud();
            let progress = handle.current_progress_permille();
            state.renderer.message(&status);
            state
                .renderer
                .draw_with_progress(distance, hud_title, &sub_hud, progress);
            let hdc = unsafe { GetDC(hwnd) };
            if !hdc.is_null() {
                unsafe {
                    blit_frame(hwnd, hdc, state.renderer.pixels());
                    ReleaseDC(hwnd, hdc);
                }
            }
        }
    }

    unsafe {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        DestroyWindow(hwnd);
    }
    Ok(())
}

#[cfg(not(windows))]
pub fn run_native_gdi_window(
    _handle: &IntroHandle,
    _hud_title: &str,
    _close_on_click: bool,
) -> Result<()> {
    Ok(())
}

/// Checks whether a given PID owns any visible top-level non-zero-sized window.
#[cfg(windows)]
pub fn process_has_visible_window(pid: u32) -> bool {
    use windows_sys::Win32::Foundation::{HWND, LPARAM, RECT};
    use windows_sys::Win32::UI::WindowsAndMessaging::{
        EnumWindows, GetClientRect, GetWindowThreadProcessId, IsWindowVisible,
    };

    struct Probe {
        pid: u32,
        found: bool,
    }

    unsafe extern "system" fn callback(hwnd: HWND, lparam: LPARAM) -> i32 {
        unsafe {
            let probe = &mut *(lparam as *mut Probe);
            let mut win_pid = 0u32;
            GetWindowThreadProcessId(hwnd, &mut win_pid);
            if win_pid == probe.pid && IsWindowVisible(hwnd) != 0 {
                let mut rc: RECT = std::mem::zeroed();
                if GetClientRect(hwnd, &mut rc) != 0
                    && (rc.right - rc.left) >= 320
                    && (rc.bottom - rc.top) >= 200
                {
                    probe.found = true;
                    return 0; // Stop enumerating.
                }
            }
            1
        }
    }

    let mut probe = Probe { pid, found: false };
    // SAFETY: `probe` lives on stack for the synchronous duration of `EnumWindows`.
    unsafe {
        EnumWindows(Some(callback), (&mut probe as *mut Probe) as LPARAM);
    }
    probe.found
}

#[cfg(not(windows))]
pub fn process_has_visible_window(_pid: u32) -> bool {
    false
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn screen_code_maps_zero_to_o_and_folds_lowercase() {
        assert_eq!(screen_code('0'), 15);
        assert_eq!(screen_code('O'), 15);
        assert_eq!(screen_code('a'), 1);
        assert_eq!(screen_code('A'), 1);
        assert_eq!(screen_code(' '), 32);
        assert_eq!(screen_code('~'), 32);
    }

    #[test]
    fn renderer_decodes_assets_and_draws_hud_and_scroller() {
        let mut r = C64Renderer::new().expect("embedded C64 assets decode cleanly");
        assert_eq!(r.pixels().len(), WIDTH * HEIGHT);
        let initial = r.pixels().to_vec();

        r.message("WARMING PIPELINE CACHE  COMPILING SHADERS");
        r.draw(0, "LEGEND V0.1.0 (TESTSHA)");
        // HUD at rows 12..20 must differ from blank background.
        let hud_changed = (12 * WIDTH..20 * WIDTH).any(|i| r.pixels()[i] != initial[i]);
        assert!(hud_changed, "HUD text must render onto top rows");

        // Advance past right edge so scroller glyphs visibly enter rows 489..521.
        for tick in 1..=200 {
            r.draw(4 * tick, "LEGEND V0.1.0 (TESTSHA)");
        }
        let scroller_changed = (489 * WIDTH..521 * WIDTH).any(|i| r.pixels()[i] != initial[i]);
        assert!(scroller_changed, "the metallic scroller must draw into rows 489..521");
    }

    #[test]
    fn a_picture_stays_up_for_whole_refreshes_at_50_to_75_a_second() {
        for (hz, divisor) in [(50, 1), (60, 1), (75, 1), (100, 2), (120, 2), (144, 2), (165, 3), (180, 3), (240, 4), (360, 6)] {
            assert_eq!(vsync_divisor(hz), divisor, "{hz} Hz");
            assert!((50..=75).contains(&(hz / divisor)), "{hz} Hz");
        }
        // Not known, and rates no monitor has.
        assert_eq!([0, 1, 24, 30].map(vsync_divisor), [1; 4]);
        assert!(vsync_divisor(u32::MAX) > 1);
    }

    /// Every `divisor`th beat draws, and no loop ever runs without a wait.
    #[test]
    fn the_raster_draws_evenly_and_never_spins() {
        let start = Instant::now();
        let at = |us: u64| start + Duration::from_micros(us);
        let mut raster = Raster::new(144);
        let drawn: Vec<bool> = (0..8).map(|i| raster.beat(true, at(i * 6944))).map(|b| (assert!(!b.sleep), b.draw).1).collect();
        assert_eq!(drawn, [false, true, false, true, false, true, false, true]);
        // A single early one (a late picture before it) changes nothing.
        assert_eq!(raster.beat(true, at(7 * 6944 + 900)), Beat { draw: false, sleep: false });
        // No desktop to wait for: the timer, and a picture each time.
        assert_eq!(raster.beat(false, at(70_000)), Beat { draw: true, sleep: true });
        // It says it waited and did not: after a few the timer as well, until it waits again.
        let mut now = 80_000;
        raster.beat(true, at(now));
        let mut slept = 0;
        for _ in 0..100 {
            now += 100;
            if raster.beat(true, at(now)).sleep {
                slept += 1;
                now += 16_000;
                raster.slept(at(now));
            }
        }
        assert_eq!(slept, 100 - TOO_EARLY as usize + 1);
        assert!(!raster.beat(true, at(now + 6944)).sleep);
    }

    /// The steps of `seconds` of scroller at `hz` (as the monitor runs, not as Windows rounds it),
    /// every wait's end off by up to `jitter` seconds.
    fn steps(hz: f64, seconds: f64, jitter: f64) -> Vec<u64> {
        let said = hz.round() as u32;
        let divisor = vsync_divisor(said);
        let mut scroll = Scroll::new(said, divisor);
        let start = Instant::now();
        let picture = f64::from(divisor) / hz;
        let mut before = 0;
        (1..=(seconds / picture).round() as u32)
            .map(|i| {
                let off = [0.0, 1.0, 0.3, 0.8, 0.1][i as usize % 5] * jitter;
                let now = scroll.next(start + Duration::from_secs_f64(f64::from(i) * picture + off));
                let step = now - before;
                before = now;
                step
            })
            .collect()
    }

    #[test]
    fn the_scroller_is_as_fast_on_every_monitor() {
        for hz in [50.0, 59.94, 60.0, 75.0, 100.0, 120.0, 144.0, 165.0, 180.0, 240.0, 360.0] {
            for jitter in [0.0, 0.001] {
                let steps = steps(hz, 10.0, jitter);
                let way: u64 = steps.iter().sum();
                assert!((2376..=2424).contains(&way), "{hz} Hz: {way} pixels in 10 s");
                // Even: the two whole pixels around the mean, nothing else.
                let mean = 2400.0 / steps.len() as f64;
                let (least, most) = (steps.iter().min().unwrap(), steps.iter().max().unwrap());
                assert!(*least + 1 >= *most, "{hz} Hz: steps of {least} to {most}, {mean:.2} on average");
            }
        }
        // Where the pixels come out even, every picture gets the same: as it always was at 60 Hz.
        for hz in [59.94, 60.0, 120.0, 240.0] {
            assert!(steps(hz, 10.0, 0.001).iter().all(|&step| step == 4), "{hz} Hz");
        }
    }

    #[test]
    fn a_hang_makes_no_jump_and_a_wrong_rate_is_found_out() {
        let start = Instant::now();
        let mut scroll = Scroll::new(60, 1);
        let before = scroll.next(start);
        let after = scroll.next(start + Duration::from_secs(5));
        assert!((4..=5).contains(&(after - before)), "{} pixels", after - before);
        // Windows says 60, the desktop comes 30 times a second (over remote desktop, say).
        let mut scroll = Scroll::new(60, 1);
        let at = |i: u32| start + Duration::from_secs_f64(f64::from(i) / 30.0);
        let settled = (0..=60).map(|i| scroll.next(at(i))).last().unwrap();
        let way = (61..=360).map(|i| scroll.next(at(i))).last().unwrap() - settled;
        assert!((2376..=2424).contains(&way), "{way} pixels in 10 s");
        // A rate not known counts as 60.
        assert_eq!(Scroll::new(0, vsync_divisor(0)).next(start), 4);
    }

    #[test]
    fn warm_vs_cold_intro_policy_enforces_zero_artificial_wait() {
        let cold_empty = CacheStats::default();
        assert!(should_show_cold_intro(&cold_empty, false));

        let cold_no_pipelines = CacheStats {
            shaders_files: 1200,
            has_created_pipelines_bin: false,
            ..CacheStats::default()
        };
        assert!(should_show_cold_intro(&cold_no_pipelines, false));

        let cold_no_shaders = CacheStats {
            shaders_files: 0,
            has_created_pipelines_bin: true,
            ..CacheStats::default()
        };
        assert!(should_show_cold_intro(&cold_no_shaders, false));

        let warm = CacheStats {
            shaders_files: 25_000,
            has_created_pipelines_bin: true,
            ..CacheStats::default()
        };
        // Warm cache launches directly with 0 ms delay (no intro!).
        assert!(!should_show_cold_intro(&warm, false));
        // Explicit prewarm still shows the intro while prewarm runs.
        assert!(should_show_cold_intro(&warm, true));
    }

    #[test]
    fn parses_real_larp_startup_milestones_into_c64_status() {
        assert!(status_from_log_line("INFO larp_gpu::host: host device: D3D12 device made").is_some());
        assert!(status_from_log_line("INFO larp_gpu::pipeline::make: pipelines: those of the title's creations in earlier runs are queued").is_some());
        assert!(status_from_log_line("INFO larp_gpu::pipeline::make: pipelines: every queued one is made, the title gets its input").is_some());
        assert!(status_from_log_line("   ").is_none());
    }

    #[test]
    fn renderer_phase_update_does_not_rewind_visible_scroller() {
        let mut r = C64Renderer::new().unwrap();
        r.message("PHASE ONE  DETAIL A");
        for tick in 0..80 {
            r.draw(4 * tick, "LEGEND");
        }
        let emitted_before = r.emitted;
        r.message("PHASE TWO  DETAIL B");
        r.draw(4 * 81, "LEGEND");
        assert!(r.emitted >= emitted_before);
        assert_eq!(r.fields[0], "PHASE TWO");
    }

    #[test]
    fn early_status_updates_do_not_cut_the_greeting() {
        let mut r = C64Renderer::new().unwrap();
        assert!(
            GREETING.chars().all(|c| c == ' ' || r.font[screen_code(c)].iter().any(|&row| row != 0)),
            "every character of the greeting needs a glyph"
        );
        let init = parse_prewarm_line("PREWARM_INIT").unwrap().scroller.unwrap();
        let scan = parse_prewarm_line("PREWARM_SCAN 26084").unwrap().scroller.unwrap();
        let mut shown = String::new();
        for tick in 0..8 * (GREETING.len() as u64 + 60) {
            r.message(match tick {
                0..25 => "STARTING",
                25..50 => init.as_str(),
                _ => scan.as_str(),
            });
            let before = r.emitted;
            r.draw(4 * tick, "LEGEND");
            for i in before..r.emitted {
                shown.push(r.visible[i as usize % r.visible.len()]);
            }
        }
        let status = shown.strip_prefix(GREETING).expect("the greeting runs first and whole");
        // The newest status follows at once, from its start; the greeting runs once.
        assert!(scan.starts_with(status[2..].split("  ").next().unwrap()), "got {status}");
        assert!(status.starts_with("  ") && !status.contains("GREETINGS"));
    }

    #[test]
    fn parses_live_prewarm_progress_and_draws_progress_bar() {
        let init = parse_prewarm_line("PREWARM_INIT").unwrap();
        assert_eq!(init.progress_permille, Some(1));

        let scan = parse_prewarm_line("PREWARM_SCAN 26084").unwrap();
        assert!(scan.scroller.unwrap().contains("26084"));

        let mid = parse_prewarm_line("PREWARM 13042 26084 100 12942").unwrap();
        assert_eq!(mid.progress_permille, Some(500));
        assert!(mid.sub_hud.as_deref().unwrap().contains("50 PCT"));

        // Optional 5th weighted permille overrides linear ratio cleanly (e.g., heavy early shaders) with no ETA.
        let weighted = parse_prewarm_line("PREWARM 1322 26084 0 1322 240").unwrap();
        assert_eq!(weighted.progress_permille, Some(240));
        let weighted_hud = weighted.sub_hud.unwrap();
        assert!(weighted_hud.contains("24 PCT"), "got {weighted_hud}");
        assert!(!weighted_hud.contains("ETA"));

        // Stage-2 boot milestones climb monotonically with no ETA.
        let b1 = boot_progress_from_log_line("build  Xbox Series master").unwrap();
        let b2 = boot_progress_from_log_line("INFO larp_gpu::host: host device: D3D12 device made").unwrap();
        let b3 = boot_progress_from_log_line("INFO larp_gpu::pipeline::make: pipelines: every queued one is made").unwrap();
        assert!(b1.1 < b2.1 && b2.1 < b3.1);
        assert!(!b1.0.contains("ETA") && !b2.0.contains("ETA") && !b3.0.contains("ETA"));

        let done = parse_prewarm_line("PREWARM_DONE 26084 26084 100 25984 42000").unwrap();
        assert_eq!(done.progress_permille, Some(1000));

        let mut r = C64Renderer::new().unwrap();
        let before = r.pixels().to_vec();
        r.draw_with_progress(10, "LEGEND", "SHADERS 13042 / 26084  50 PCT", 500);
        let sub_changed = (32 * WIDTH..40 * WIDTH).any(|i| r.pixels()[i] != before[i]);
        let bar_changed = (48 * WIDTH..60 * WIDTH).any(|i| r.pixels()[i] != before[i]);
        let art_untouched = (80 * WIDTH..470 * WIDTH).all(|i| r.pixels()[i] == before[i]);
        assert!(sub_changed, "status text must draw into pure-black top border rows 32..40");
        assert!(bar_changed, "prewarm progress bar must draw into pure-black top border rows 48..60");
        assert!(art_untouched, "artwork and text bar (rows 80..469) must remain 100% untouched");
    }
}
