// Adapted from fixafail/Razor 9a53a31, 4684b4b and skuza-oss/vodka (GPL-3.0-or-later). See CREDITS.md.
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Legend[FAC] source file with adapted parts. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Lossless, comment-preserving `settings.ini` reader/writer compatible with
//! `larp-game` and `larp-hle`, plus hardware-aware presets and configuration
//! safety warnings.

use std::borrow::Cow;
use std::fs;
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};

use anyhow::{Context, Result};

use crate::config::{CardBudget, ConsoleProfile, LauncherConfig, MaxTextureDim};
use crate::system_probe::{GpuVendor, HardwareProbe};

/// Valid resolution presets accepted directly by `larp-game::settings`.
pub const RESOLUTION_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (Title Saved)"),
    ("1280x720", "1280x720 (720p)"),
    ("1664x936", "1664x936 (936p)"),
    ("1920x1080", "1920x1080 (1080p)"),
    ("2560x1440", "2560x1440 (1440p)"),
    ("3440x1440", "3440x1440 (UW 1440p)"),
    ("3840x1200", "3840x1200 (UW 1200p)"),
    ("3840x2160", "3840x2160 (4K UHD)"),
    ("5120x1440", "5120x1440 (32:9 DQHD)"),
];

pub const UPSCALER_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (DLSS if available, else FSR)"),
    ("dlss", "NVIDIA DLSS"),
    ("fsr", "AMD FSR (FSR 4 / 3.1)"),
    ("dittosr", "DittoSR"),
    ("off", "Off (Title Built-in)"),
];

pub const UPSCALER_MODE_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (Quality)"),
    ("native", "Native (100% AA)"),
    ("ultra quality", "Ultra Quality (77%)"),
    ("quality", "Quality (67%)"),
    ("balanced", "Balanced (58%)"),
    ("performance", "Performance (50%)"),
    ("ultra performance", "Ultra Performance (33%)"),
];

pub const SHARPENING_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (Off)"),
    ("off", "Off (0.0)"),
    ("0.1", "0.1"),
    ("0.2", "0.2"),
    ("0.3", "0.3"),
    ("0.4", "0.4"),
    ("0.5", "0.5"),
    ("0.6", "0.6"),
    ("0.7", "0.7"),
    ("0.8", "0.8"),
    ("0.9", "0.9"),
    ("1", "1.0"),
];

/// Frame rate caps passed via `LARP_FRAME_RATE` (which accepts 1..=1000).
pub const FRAME_RATE_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (Title Target)"),
    ("60", "60 FPS"),
    ("90", "90 FPS"),
    ("120", "120 FPS"),
    ("144", "144 FPS"),
    ("165", "165 FPS"),
    ("240", "240 FPS"),
    ("1000", "1000 (Unlimited)"),
];

pub const REFLEX_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (On)"),
    ("off", "Off"),
    ("on", "On"),
    ("boost", "On + Boost"),
];

/// Every frame-generation factor the launcher offers. `3x` / `4x` (DLSS Multi
/// Frame Generation) are only shown and kept where [`max_frame_generation`]
/// allows them; the runtime (`larp-game` `frame_generation`) also takes them.
pub const FRAME_GEN_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (Off)"),
    ("off", "Off (Most Stable)"),
    ("2x", "2x (1 generated frame)"),
    ("3x", "3x (2 generated · RTX 50 DLSS MFG)"),
    ("4x", "4x (3 generated · RTX 50 DLSS MFG)"),
];

/// Highest DLSS Multi Frame Generation factor the launcher unlocks.
pub const MFG_MAX_FACTOR: u32 = 4;

/// The `N` of a `frame_generation` value `Nx` (`2x` -> 2), `None` for
/// `off` / `default` / anything else.
pub fn frame_generation_factor(value: &str) -> Option<u32> {
    let v = value.trim().to_ascii_lowercase();
    let n: u32 = v.strip_suffix('x')?.parse().ok()?;
    (2..=6).contains(&n).then_some(n)
}

/// The highest frame-generation factor safe on `hw` with `frame_generator`:
/// - `4` (3x and 4x unlocked) only on NVIDIA RTX 50 (Blackwell, native MFG)
///   with more than 8 GB VRAM, with DLSS Frame Generation present and selected
///   (`dlss`, or `default`, which the runtime resolves to DLSS when it can);
/// - `2` everywhere else: RTX 40 and older (the runtime would hold DLSS-G at 2x
///   anyway), <= 8 GB VRAM (frame buffers per generated frame), FSR FG / DittoSR
///   (one generated frame) and MVFG (kept at the stable 2x by the launcher).
pub fn max_frame_generation(hw: &HardwareProbe, frame_generator: &str) -> u32 {
    let generator = frame_generator.trim().to_ascii_lowercase();
    let dlss_fg = matches!(generator.as_str(), "" | "default" | "dlss") && hw.dlss_fg_present;
    if dlss_fg && hw.is_nvidia_blackwell() && !hw.is_low_vram_gpu() {
        MFG_MAX_FACTOR
    } else {
        2
    }
}

/// Frame-generation choices for the GRAPHICS tab on `hw` with `frame_generator`.
pub fn safe_frame_generation_choices(hw: &HardwareProbe, frame_generator: &str) -> Vec<(&'static str, &'static str)> {
    let max = max_frame_generation(hw, frame_generator);
    FRAME_GEN_CHOICES
        .iter()
        .copied()
        .filter(|&(v, _)| frame_generation_factor(v).is_none_or(|n| n <= max))
        .collect()
}

pub const FRAME_GENERATOR_CHOICES: &[(&str, &str)] = &[
    ("default", "Auto (Best Available)"),
    ("dlss", "NVIDIA DLSS FG"),
    ("fsr", "AMD FSR FG"),
    ("mvfg", "MVFG (Built-in, any GPU)"),
];

/// Exact values accepted by `larp-game::settings` for `texture_detail`.
pub const TEXTURE_DETAIL_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (Full)"),
    ("full", "Full (Native Mips)"),
    ("1 level down", "High (1 level down)"),
    ("2 levels down", "Medium / Low (2 levels down)"),
];

pub const SWITCH_CHOICES: &[(&str, &str)] = &[
    ("default", "Default"),
    ("off", "Off"),
    ("on", "On"),
];

pub const LANGUAGE_CHOICES: &[(&str, &str)] = &[
    ("default", "Auto (System)"),
    ("en", "English (en)"),
    ("de", "Deutsch (de)"),
    ("fr", "Français (fr)"),
    ("es", "Español (es)"),
    ("it", "Italiano (it)"),
    ("pl", "Polski (pl)"),
    ("pt-BR", "Português (pt-BR)"),
    ("ru", "Русский (ru)"),
    ("tr", "Türkçe (tr)"),
    ("zh-CN", "简体中文 (zh-CN)"),
    ("zh-TW", "繁體中文 (zh-TW)"),
];

pub const EXPOSURE_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (0.0 EV)"),
    ("-2.0", "-2.0 EV"),
    ("-1.5", "-1.5 EV"),
    ("-1.0", "-1.0 EV"),
    ("-0.75", "-0.75 EV"),
    ("-0.5", "-0.5 EV"),
    ("-0.25", "-0.25 EV"),
    ("0.0", "0.0 EV"),
    ("+0.25", "+0.25 EV"),
    ("+0.5", "+0.5 EV"),
    ("+0.75", "+0.75 EV"),
    ("+1.0", "+1.0 EV"),
    ("+1.5", "+1.5 EV"),
    ("+2.0", "+2.0 EV"),
];

pub const HUD_SCALE_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (100%)"),
    ("50%", "50%"),
    ("75%", "75%"),
    ("100%", "100%"),
    ("125%", "125%"),
    ("150%", "150%"),
];

pub const HUD_PLACEMENT_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (Centered)"),
    ("centered", "Centered (16:9 Safe)"),
    ("screen edges", "Screen Edges (Ultrawide)"),
];

pub const KEEP_PIPELINES_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (Off)"),
    ("off", "Off"),
    ("on", "On (64 GB+ RAM only)"),
];

pub const AUDIO_BUFFER_CHOICES: &[(&str, &str)] = &[
    // A RAM reading of zero is unknown. Only the title thread count applies then.
    ("default", "Auto (85 ms for <=18 GiB RAM or <=12 title threads, else 43 ms)"),
    ("low", "Low (21 ms — Stock Console)"),
    ("normal", "Normal (43 ms — Balanced)"),
    ("high", "High (85 ms — Anti-Crackle / Bluetooth)"),
    ("safe", "Safe (128 ms — Low-Spec / Heavy CPU)"),
];

pub const AUDIO_REVERB_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (On)"),
    ("on", "On (Full Convolution Reverb)"),
    ("off", "Off (Dry Bypass — Saves Audio CPU)"),
];

/// Quality tiers accepted by `[untested]` graphics options managed by presets.
pub const QUALITY_TIER_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (Title Built-in)"),
    ("low", "Low"),
    ("medium", "Medium"),
    ("high", "High"),
    ("ultra", "Ultra"),
];

/// Section target inside `settings.ini`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum IniSection {
    Picture,
    Layer,
    Untested,
}

impl IniSection {
    const fn header(self) -> &'static str {
        match self {
            Self::Picture => "picture",
            Self::Layer => "layer",
            Self::Untested => "untested",
        }
    }
}

/// Lossless line-oriented `settings.ini` representation matching `larp-hle::settings::file`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SettingsIniFile {
    lines: Vec<String>,
}

impl Default for SettingsIniFile {
    fn default() -> Self {
        Self::parse(DEFAULT_SETTINGS_TEMPLATE)
    }
}

const DEFAULT_SETTINGS_TEMPLATE: &str = "\
; Legend compatibility layer settings (compatible with larp settings.ini).
; `default` leaves the title's or layer's built-in value untouched.

[picture]
language = default
resolution = default
upscaler = default
upscaler_mode = default
upscaler_sharpening = default
hud_placement = default
hud_scale = default
exposure = default
frame_generation = default
frame_generator = default
reflex = default
texture_detail = default
first_person = default
motion_blur = default

[layer]
pipeline_cache_dir = default
keep_graphics_pipelines = default
audio_buffer = default
audio_reverb = default
";

impl SettingsIniFile {
    /// Decodes raw bytes (UTF-16 LE/BE, UTF-8 with optional BOM, or lossy ANSI) into text.
    pub fn decode_bytes(bytes: &[u8]) -> String {
        let decode_utf16 = |rest: &[u8], word: fn([u8; 2]) -> u16| {
            let words = rest.chunks_exact(2).map(|c| word([c[0], c[1]]));
            let mut text: String = char::decode_utf16(words)
                .map(|c| c.unwrap_or('\u{FFFD}'))
                .collect();
            if !rest.len().is_multiple_of(2) {
                text.push('\u{FFFD}');
            }
            text
        };
        let text = match bytes {
            [0xFF, 0xFE, rest @ ..] => decode_utf16(rest, u16::from_le_bytes),
            [0xFE, 0xFF, rest @ ..] => decode_utf16(rest, u16::from_be_bytes),
            [0xEF, 0xBB, 0xBF, rest @ ..] => String::from_utf8_lossy(rest).into_owned(),
            _ => String::from_utf8_lossy(bytes).into_owned(),
        };
        text.strip_prefix('\u{FEFF}').unwrap_or(&text).to_owned()
    }

    pub fn parse(text: &str) -> Self {
        let lines = text
            .trim_start_matches('\u{FEFF}')
            .lines()
            .map(str::to_owned)
            .collect();
        Self { lines }
    }

    pub fn load_or_default(path: &Path) -> Result<Self> {
        match fs::read(path) {
            Ok(bytes) => Ok(Self::parse(&Self::decode_bytes(&bytes))),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(Self::default()),
            Err(e) => Err(e).with_context(|| format!("reading {}", path.display())),
        }
    }

    /// Returns the last value assigned to `key` (matching `larp-hle` precedence).
    pub fn get(&self, key: &str) -> Option<String> {
        let mut found = None;
        for line in &self.lines {
            if let Some((k, v)) = parse_entry(line)
                && k.eq_ignore_ascii_case(key)
            {
                found = Some(v.to_owned());
            }
        }
        found
    }

    /// Updates `key = value` in place at its last occurrence (preserving inline comments),
    /// or inserts it at the end of `section` if absent.
    pub fn set(&mut self, key: &str, value: &str, section: IniSection) {
        self.set_under(key, value, Some(&format!("[{}]", section.header())));
    }

    /// [`Self::set`] for a section given by its header line; `None` is the part before the first
    /// header.
    fn set_under(&mut self, key: &str, value: &str, header: Option<&str>) {
        let formatted = format!("{key} = {}", format_ini_value(value));
        if let Some(idx) = self
            .lines
            .iter()
            .rposition(|l| parse_entry(l).is_some_and(|(k, _)| k.eq_ignore_ascii_case(key)))
        {
            self.lines[idx] = match inline_comment(&self.lines[idx]) {
                Some(comment) => format!("{formatted} {comment}"),
                None => formatted,
            };
            return;
        }

        let Some(header) = header else {
            let first = self.lines.iter().position(|l| l.trim().starts_with('['));
            self.lines.insert(first.unwrap_or(self.lines.len()), formatted);
            return;
        };
        if let Some(start) = self
            .lines
            .iter()
            .position(|l| l.trim().eq_ignore_ascii_case(header))
        {
            let end = self.lines[start + 1..]
                .iter()
                .position(|l| l.trim().starts_with('['))
                .map_or(self.lines.len(), |n| start + 1 + n);
            let after = (start + 1..end)
                .rev()
                .find(|&i| parse_entry(&self.lines[i]).is_some())
                .unwrap_or(start);
            self.lines.insert(after + 1, formatted);
        } else {
            if self.lines.last().is_some_and(|l| !l.trim().is_empty()) {
                self.lines.push(String::new());
            }
            self.lines.push(header.to_owned());
            self.lines.push(formatted);
        }
    }

    pub fn to_text(&self) -> String {
        let mut out = self.lines.join("\n");
        out.push('\n');
        out
    }

    /// Atomically writes `settings.ini` via temporary sibling file and rename,
    /// retrying transient `PermissionDenied` errors (e.g., Windows Defender or
    /// indexer briefly holding the destination open).
    ///
    /// The temporary file has a name of the launcher's own: the game writes the same file through
    /// `settings.ini.new`, and two writers must not share one.
    pub fn save(&self, path: &Path) -> Result<()> {
        static SAVES: AtomicU64 = AtomicU64::new(0);
        if let Some(parent) = path.parent()
            && !parent.as_os_str().is_empty()
        {
            fs::create_dir_all(parent)
                .with_context(|| format!("creating {}", parent.display()))?;
        }
        let mut name = path.file_name().unwrap_or("settings.ini".as_ref()).to_os_string();
        name.push(format!(
            ".legend-launcher-{}-{}.new",
            std::process::id(),
            SAVES.fetch_add(1, Ordering::Relaxed)
        ));
        let tmp = path.with_file_name(name);
        let saved = fs::write(&tmp, self.to_text())
            .with_context(|| format!("writing {}", tmp.display()))
            .and_then(|()| rename_replacing(&tmp, path));
        if saved.is_err() {
            let _ = fs::remove_file(&tmp);
        }
        saved
    }

    /// `self` is the file the launcher read, `untouched`, with the launcher's settings written into
    /// it; `disk` is the file as it is now, written to by the game's own menu since. Every key
    /// whose value here differs from `untouched` is set in `disk`, every other one keeps its value
    /// there. The launcher only sets keys, so a key missing here is left as it is on disk too.
    pub fn merged_into(&self, untouched: &Self, mut disk: Self) -> Self {
        let before = untouched.entries();
        let mut header = None;
        for line in &self.lines {
            if line.trim().starts_with('[') {
                header = Some(line.trim());
            }
            let Some((key, value)) = parse_entry(line) else {
                continue;
            };
            // Only the last value of a key counts, as in `get`.
            if self.get(key).as_deref() != Some(value) {
                continue;
            }
            let was = before.iter().find(|(k, _)| k.eq_ignore_ascii_case(key));
            if was.is_none_or(|(_, v)| v != value) {
                disk.set_under(key, value, header);
            }
        }
        disk
    }

    /// The file without its entries for `keys` (case-insensitive).
    pub fn without_keys(mut self, keys: &[&str]) -> Self {
        self.lines.retain(|line| {
            parse_entry(line).is_none_or(|(key, _)| !keys.iter().any(|k| k.eq_ignore_ascii_case(key)))
        });
        self
    }

    /// Every `key = value` entry, once per key (case-insensitive), in the order
    /// keys first appear, each with its last value (matching `larp-hle`).
    pub fn entries(&self) -> Vec<(String, String)> {
        let mut out: Vec<(String, String)> = Vec::new();
        for line in &self.lines {
            if let Some((k, v)) = parse_entry(line) {
                match out.iter_mut().find(|(seen, _)| seen.eq_ignore_ascii_case(k)) {
                    Some(entry) => entry.1 = v.to_owned(),
                    None => out.push((k.to_owned(), v.to_owned())),
                }
            }
        }
        out
    }

    /// Returns a map of all parsed key/value entries (last occurrence wins).
    #[cfg(test)]
    pub fn entries_map(&self) -> std::collections::HashMap<String, String> {
        let mut map = std::collections::HashMap::new();
        for line in &self.lines {
            if let Some((k, v)) = parse_entry(line) {
                map.insert(k.to_owned(), v.to_owned());
            }
        }
        map
    }
}

/// Atomically renames `tmp` onto `path`, retrying transient `PermissionDenied`
/// errors up to 20 times (500 ms total) when an AV scanner briefly locks `path`.
// Adapted from readmet3xt-lab/Beer-by-Foxhound 7cfbd14 (GPL-3.0-or-later).
pub(crate) fn rename_replacing(tmp: &Path, path: &Path) -> Result<()> {
    retry_rename(tmp, path, |from, to| fs::rename(from, to), std::thread::sleep)
        .with_context(|| format!("replacing {}", path.display()))
}

fn is_transient_rename_error(e: &std::io::Error) -> bool {
    if e.kind() == std::io::ErrorKind::PermissionDenied {
        return true;
    }
    #[cfg(windows)]
    if matches!(e.raw_os_error(), Some(32 | 33)) {
        // ERROR_SHARING_VIOLATION (32) / ERROR_LOCK_VIOLATION (33) from AV/indexer locks.
        return true;
    }
    false
}

fn retry_rename(
    tmp: &Path,
    path: &Path,
    mut rename: impl FnMut(&Path, &Path) -> std::io::Result<()>,
    mut sleep: impl FnMut(std::time::Duration),
) -> std::io::Result<()> {
    let mut retries = 20u32;
    loop {
        match rename(tmp, path) {
            Ok(()) => return Ok(()),
            Err(e) if is_transient_rename_error(&e) && retries > 0 => {
                retries -= 1;
                sleep(std::time::Duration::from_millis(25));
            }
            Err(e) => return Err(e),
        }
    }
}

fn split_value(value: &str) -> (&str, Option<usize>) {
    let start = value.len() - value.trim_start().len();
    if let Some(rest) = value[start..].strip_prefix('"') {
        let mut quotes = rest.match_indices('"').map(|(at, _)| at);
        let end = quotes
            .clone()
            .find(|&at| rest[at + 1..].trim_start().starts_with([';', '#']))
            .or_else(|| {
                quotes
                    .next_back()
                    .filter(|&at| rest[at + 1..].trim().is_empty())
            });
        if let Some(end) = end {
            let after = start + 1 + end + 1;
            let comment = value[after..].find([';', '#']).map(|at| after + at);
            return (&rest[..end], comment);
        }
    }
    let comment = value.find([';', '#']);
    (value[..comment.unwrap_or(value.len())].trim(), comment)
}

fn format_ini_value(value: &str) -> Cow<'_, str> {
    if value.contains([';', '#']) || value.trim() != value || value.starts_with('"') {
        format!("\"{value}\"").into()
    } else {
        value.into()
    }
}

fn parse_entry(line: &str) -> Option<(&str, &str)> {
    let trimmed = line.trim();
    if trimmed.is_empty() || trimmed.starts_with([';', '#', '[']) {
        return None;
    }
    let (key, val) = trimmed.split_once('=')?;
    Some((key.trim(), split_value(val).0))
}

fn inline_comment(line: &str) -> Option<&str> {
    let (_, val) = line.split_once('=')?;
    let at = split_value(val).1?;
    Some(val[at..].trim_end())
}

/// The title's own quality levels that `Legend Max FPS` sets to `low`, besides
/// [`GraphicsSettings::rt_local_shadows`]. Only levels of effects. Nothing here leaves out
/// objects or draws, limits streaming, or is a switch known to draw wrong.
/// The indirect light is not among them: `global_illumination_quality = low` alone makes the
/// light near lamps flicker at night, and neither console uses that level by default.
/// Measured on an RTX 4080 (city, 1440p, Series S at performance scale), then still with the
/// indirect light at `low`: 17.8 ms on the card against 18.5 at the title's defaults, and no new
/// message of the D3D12 debug layer. Leaving the indirect light alone cost no measurable time.
pub const ENGINE_LOWEST_KEYS: &[&str] = &[
    "directional_shadow_quality",
    "lighting_quality",
    "local_shadow_quality",
    "mirror_quality",
    "particle_quality",
    "reflection_quality",
    "subsurface_scatter_quality",
    "volumetrics_quality",
    "volumetrics_lighting_quality",
    "water_quality",
    "water_lighting_quality",
];

/// What the next write of `settings.ini` does with [`ENGINE_LOWEST_KEYS`].
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub enum EngineLowest {
    /// Leaves them as they stand: they are the player's.
    #[default]
    Keep,
    /// Sets all of them to `low`.
    Set,
    /// Gives those at `low` back to the title's default.
    Clear,
}

/// Editable view of Legend's graphics & layer settings backed by `settings.ini`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct GraphicsSettings {
    pub resolution: String,
    pub custom_resolution: String,
    pub use_custom_resolution: bool,
    pub upscaler: String,
    pub upscaler_mode: String,
    pub upscaler_sharpening: String,
    pub reflex: String,
    pub frame_generation: String,
    pub frame_generator: String,
    pub texture_detail: String,
    pub motion_blur: String,
    pub language: String,
    pub first_person: String,
    pub exposure: String,
    pub hud_scale: String,
    pub hud_placement: String,
    pub pipeline_cache_dir: String,
    pub keep_graphics_pipelines: String,
    pub audio_buffer: String,
    pub audio_reverb: String,
    pub rt_local_shadows: String,
    pub engine_lowest: EngineLowest,
}

impl Default for GraphicsSettings {
    fn default() -> Self {
        Self {
            resolution: "default".to_owned(),
            custom_resolution: String::new(),
            use_custom_resolution: false,
            upscaler: "default".to_owned(),
            upscaler_mode: "default".to_owned(),
            upscaler_sharpening: "default".to_owned(),
            reflex: "default".to_owned(),
            frame_generation: "default".to_owned(),
            frame_generator: "default".to_owned(),
            texture_detail: "default".to_owned(),
            motion_blur: "default".to_owned(),
            language: "default".to_owned(),
            first_person: "default".to_owned(),
            exposure: "default".to_owned(),
            hud_scale: "default".to_owned(),
            hud_placement: "default".to_owned(),
            pipeline_cache_dir: "default".to_owned(),
            keep_graphics_pipelines: "default".to_owned(),
            audio_buffer: "default".to_owned(),
            audio_reverb: "default".to_owned(),
            rt_local_shadows: "default".to_owned(),
            engine_lowest: EngineLowest::Keep,
        }
    }
}

impl GraphicsSettings {
    pub fn from_ini(ini: &SettingsIniFile) -> Self {
        let mut s = Self::default();
        let read_choice = |key: &str, choices: &[(&str, &str)]| -> String {
            ini.get(key)
                .and_then(|v| {
                    choices
                        .iter()
                        .find(|(c, _)| c.eq_ignore_ascii_case(v.trim()))
                        .map(|(c, _)| (*c).to_owned())
                })
                .unwrap_or_else(|| "default".to_owned())
        };

        if let Some(res) = ini.get("resolution") {
            let trimmed = res.trim();
            if let Some((preset, _)) = RESOLUTION_CHOICES
                .iter()
                .find(|(c, _)| c.eq_ignore_ascii_case(trimmed))
            {
                s.resolution = (*preset).to_owned();
                s.use_custom_resolution = false;
            } else if !trimmed.is_empty() {
                s.use_custom_resolution = true;
                s.custom_resolution = trimmed.to_owned();
                s.resolution = trimmed.to_owned();
            }
        }

        s.upscaler = read_choice("upscaler", UPSCALER_CHOICES);
        s.upscaler_mode = read_choice("upscaler_mode", UPSCALER_MODE_CHOICES);
        s.upscaler_sharpening = read_choice("upscaler_sharpening", SHARPENING_CHOICES);
        s.reflex = read_choice("reflex", REFLEX_CHOICES);
        // Any runtime factor (2x..6x) is read as written, so the Stability Guard
        // can clamp it for this GPU instead of it silently reading as `default`.
        s.frame_generation = ini
            .get("frame_generation")
            .map(|v| v.trim().to_ascii_lowercase())
            .filter(|v| v == "off" || frame_generation_factor(v).is_some())
            .unwrap_or_else(|| "default".to_owned());
        s.frame_generator = read_choice("frame_generator", FRAME_GENERATOR_CHOICES);
        s.texture_detail = read_choice("texture_detail", TEXTURE_DETAIL_CHOICES);
        s.motion_blur = read_choice("motion_blur", SWITCH_CHOICES);
        s.language = read_choice("language", LANGUAGE_CHOICES);
        s.first_person = read_choice("first_person", SWITCH_CHOICES);
        s.exposure = read_choice("exposure", EXPOSURE_CHOICES);
        s.hud_scale = read_choice("hud_scale", HUD_SCALE_CHOICES);
        s.hud_placement = read_choice("hud_placement", HUD_PLACEMENT_CHOICES);
        s.keep_graphics_pipelines = read_choice("keep_graphics_pipelines", KEEP_PIPELINES_CHOICES);
        s.audio_buffer = read_choice("audio_buffer", AUDIO_BUFFER_CHOICES);
        s.audio_reverb = read_choice("audio_reverb", AUDIO_REVERB_CHOICES);
        s.rt_local_shadows = read_choice("rt_local_shadows", QUALITY_TIER_CHOICES);

        if let Some(pdir) = ini.get("pipeline_cache_dir") {
            let t = pdir.trim();
            if !t.is_empty() {
                s.pipeline_cache_dir = t.to_owned();
            }
        }
        s
    }

    pub fn effective_resolution(&self) -> &str {
        if self.use_custom_resolution && !self.custom_resolution.trim().is_empty() {
            self.custom_resolution.trim()
        } else {
            self.resolution.as_str()
        }
    }

    /// Writes all managed keys into `ini`, preserving every other section, key, and comment.
    pub fn apply_to_ini(&self, ini: &mut SettingsIniFile) {
        let res = self.effective_resolution();
        let res_val = if res.is_empty() { "default" } else { res };
        ini.set("language", &self.language, IniSection::Picture);
        ini.set("resolution", res_val, IniSection::Picture);
        ini.set("upscaler", &self.upscaler, IniSection::Picture);
        ini.set("upscaler_mode", &self.upscaler_mode, IniSection::Picture);
        ini.set(
            "upscaler_sharpening",
            &self.upscaler_sharpening,
            IniSection::Picture,
        );
        ini.set("hud_placement", &self.hud_placement, IniSection::Picture);
        ini.set("hud_scale", &self.hud_scale, IniSection::Picture);
        ini.set("exposure", &self.exposure, IniSection::Picture);
        ini.set(
            "frame_generation",
            &self.frame_generation,
            IniSection::Picture,
        );
        ini.set(
            "frame_generator",
            &self.frame_generator,
            IniSection::Picture,
        );
        ini.set("reflex", &self.reflex, IniSection::Picture);
        ini.set("texture_detail", &self.texture_detail, IniSection::Picture);
        ini.set("first_person", &self.first_person, IniSection::Picture);
        ini.set("motion_blur", &self.motion_blur, IniSection::Picture);

        let pdir = self.pipeline_cache_dir.trim();
        let pdir_val = if pdir.is_empty() { "default" } else { pdir };
        ini.set("pipeline_cache_dir", pdir_val, IniSection::Layer);
        ini.set(
            "keep_graphics_pipelines",
            &self.keep_graphics_pipelines,
            IniSection::Layer,
        );
        ini.set("audio_buffer", &self.audio_buffer, IniSection::Layer);
        ini.set("audio_reverb", &self.audio_reverb, IniSection::Layer);
        // Only emit `[untested] rt_local_shadows` when non-default or already present
        // in the INI, so fresh default INIs stay untouched while switching away from
        // `Legend Series X Pro` cleanly resets an earlier `high` override back to `default`.
        if !self.rt_local_shadows.eq_ignore_ascii_case("default")
            || ini.get("rt_local_shadows").is_some()
        {
            ini.set("rt_local_shadows", &self.rt_local_shadows, IniSection::Untested);
        }
        for key in ENGINE_LOWEST_KEYS {
            match self.engine_lowest {
                EngineLowest::Keep => {}
                EngineLowest::Set => ini.set(key, "low", IniSection::Untested),
                EngineLowest::Clear => {
                    if ini.get(key).is_some_and(|v| v.trim().eq_ignore_ascii_case("low")) {
                        ini.set(key, "default", IniSection::Untested);
                    }
                }
            }
        }
    }
}

/// One-click hardware-aware launcher presets.
#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
#[serde(rename_all = "kebab-case")]
pub enum HardwarePreset {
    AutoRecommended,
    HighQualitySeriesX1440p,
    Vram8GbSafeSeriesS,
    LowLatency,
    MaxFps,
    Performance,
}

impl HardwarePreset {
    // Legend[FAC] (FiXaFAiL): keep saved profiles and their DLSS upgrades intact.
    // Only the three quick choices can be applied from a new launcher's play tab.
    pub const QUICK: [Self; 3] = [Self::AutoRecommended, Self::Performance, Self::HighQualitySeriesX1440p];

    #[cfg(test)]
    pub const ALL: [Self; 6] = [
        Self::AutoRecommended,
        Self::HighQualitySeriesX1440p,
        Self::Vram8GbSafeSeriesS,
        Self::LowLatency,
        Self::MaxFps,
        Self::Performance,
    ];

    // Auto and Boost adapt their console to the card. Keep their saved IDs stable.
    pub fn console(self, hw: &HardwareProbe) -> ConsoleProfile {
        match self {
            Self::Vram8GbSafeSeriesS | Self::MaxFps | Self::Performance => ConsoleProfile::SeriesS,
            Self::HighQualitySeriesX1440p => ConsoleProfile::SeriesX,
            _ if hw.is_low_vram_gpu() => ConsoleProfile::SeriesS,
            _ => ConsoleProfile::SeriesX,
        }
    }

    pub fn available(self, hw: &HardwareProbe) -> bool {
        if hw.vram_bytes == 0 || hw.gpu_warning.is_some() {
            return false;
        }
        match self {
            // Pro includes high local shadows on the validated 16 GB class.
            Self::HighQualitySeriesX1440p => hw.vram_gib() >= 15.0,
            // The fixed 1080p preset asks for 1024 px and Balanced. Keep the
            // smaller card's 512 px and Performance by offering Auto instead.
            Self::Vram8GbSafeSeriesS => hw.vram_gib() >= LOW_VRAM_1440P_LEAST_GIB,
            _ => true,
        }
    }

    pub fn title_for(self, hw: &HardwareProbe) -> &'static str {
        match self {
            Self::LowLatency if hw.is_low_vram_gpu() => "Series S Boost",
            Self::MaxFps if hw.is_low_vram_gpu() => "Series S Max FPS",
            _ => self.title(),
        }
    }

    pub const fn title(self) -> &'static str {
        match self {
            Self::AutoRecommended => "Legend Balanced",
            Self::HighQualitySeriesX1440p => "Legend Quality",
            Self::Performance => "Legend Performance",
            Self::Vram8GbSafeSeriesS => "Legend Series S",
            Self::LowLatency => "Legend Boost",
            Self::MaxFps => "Legend Max FPS",
        }
    }
}

/// Maps the primary monitor's refresh rate to the closest safe frame-rate cap choice.
pub fn recommended_fps_cap_for_monitor(monitor_hz: u32) -> &'static str {
    if monitor_hz == 0 {
        return "60";
    }
    if monitor_hz <= 65 {
        "60"
    } else if monitor_hz <= 95 {
        "90"
    } else if monitor_hz <= 125 {
        "120"
    } else if monitor_hz <= 150 {
        "144"
    } else if monitor_hz <= 175 {
        "165"
    } else {
        "240"
    }
}

/// Picks the best verified output resolution that fits both the GPU's safe VRAM envelope
/// and the user's primary monitor (when known).
pub fn recommended_resolution_for_hardware(hw: &HardwareProbe) -> &'static str {
    let vram_gib = hw.vram_gib();
    let (mon_w, mon_h) = (hw.monitor_width, hw.monitor_height);

    // 1. Strict VRAM safety ceiling.
    let vram_max = if hw.is_low_vram_gpu() {
        "1920x1080"
    } else if hw.is_ultra_vram_gpu() {
        "3840x2160"
    } else if vram_gib >= 14.0 && mon_w >= 3440 && mon_h >= 1440 && mon_w < 3840 {
        "3440x1440"
    } else {
        "2560x1440"
    };

    // 2. Never exceed the user's physical monitor resolution when detected.
    if mon_w == 0 || mon_h == 0 {
        return vram_max;
    }
    let mon_pixels = u64::from(mon_w) * u64::from(mon_h);
    let max_pixels = resolution_pixels(vram_max).unwrap_or(2560 * 1440);
    if mon_pixels >= max_pixels {
        return vram_max;
    }
    if mon_w >= 3440 && mon_h >= 1440 && !hw.is_low_vram_gpu() && vram_gib >= 14.0 {
        "3440x1440"
    } else if mon_w >= 2560 && mon_h >= 1440 && !hw.is_low_vram_gpu() {
        "2560x1440"
    } else if mon_w >= 1920 && mon_h >= 1080 {
        "1920x1080"
    } else if mon_w >= 1664 && mon_h >= 936 {
        "1664x936"
    } else {
        "1280x720"
    }
}

/// The output sizes that switch the runtime to native ultrawide output: the
/// same three sizes as `uses_native_ultrawide` in `apps/larp/src/run.rs`, which
/// then installs `hooks::ultrawide_output`. Ultrawide has no switch of its own:
/// it is `resolution = <one of these>` in `settings.ini` (or `LARP_RESOLUTION`).
pub const ULTRAWIDE_RESOLUTIONS: [&str; 3] = ["3440x1440", "3840x1200", "5120x1440"];

/// Whether `res` is one of the runtime's native ultrawide output sizes.
pub fn is_ultrawide_resolution(res: &str) -> bool {
    ULTRAWIDE_RESOLUTIONS.iter().any(|r| r.eq_ignore_ascii_case(res.trim()))
}

/// Whether a monitor of `width x height` is clearly wider than 16:9
/// (21:9, 32:10 or 32:9).
pub fn monitor_is_ultrawide(width: u32, height: u32) -> bool {
    height > 0 && f64::from(width) / f64::from(height) >= 2.2
}

/// A short aspect name for the monitor, for the UI.
pub fn monitor_aspect_label(width: u32, height: u32) -> &'static str {
    if height == 0 {
        return "unknown";
    }
    let aspect = f64::from(width) / f64::from(height);
    if aspect >= 3.4 {
        "32:9"
    } else if aspect >= 2.9 {
        "32:10"
    } else if aspect >= 2.2 {
        "21:9"
    } else if aspect >= 1.7 {
        "16:9"
    } else {
        "16:10"
    }
}

/// The native ultrawide output size whose aspect ratio is closest to the
/// monitor's (`3440x1440` when the monitor is not ultrawide or unknown).
pub fn ultrawide_resolution_for_monitor(width: u32, height: u32) -> &'static str {
    if !monitor_is_ultrawide(width, height) {
        return ULTRAWIDE_RESOLUTIONS[0];
    }
    let aspect = f64::from(width) / f64::from(height);
    ULTRAWIDE_RESOLUTIONS
        .iter()
        .copied()
        .min_by(|a, b| {
            let d = |r: &str| {
                let (w, h) = r.split_once('x').unwrap_or(("16", "9"));
                let ra = w.parse::<f64>().unwrap_or(16.0) / h.parse::<f64>().unwrap_or(9.0);
                (ra - aspect).abs()
            };
            d(a).total_cmp(&d(b))
        })
        .unwrap_or(ULTRAWIDE_RESOLUTIONS[0])
}

/// Whether native ultrawide output fits this GPU's safe VRAM envelope: the
/// same 4K-class tier (>= 14 GB) under which [`safe_resolution_choices`] lists
/// the ultrawide sizes at all.
pub fn ultrawide_allowed(hw: &HardwareProbe) -> bool {
    !hw.is_low_vram_gpu() && (hw.is_ultra_vram_gpu() || hw.vram_gib() >= 14.0)
}

/// The output size the GRAPHICS tab's Ultrawide switch selects: the monitor's
/// closest native ultrawide size when `on`, else the best 16:9 size for this
/// GPU and monitor (never an ultrawide one).
pub fn ultrawide_switch_resolution(hw: &HardwareProbe, on: bool) -> &'static str {
    if on {
        return ultrawide_resolution_for_monitor(hw.monitor_width, hw.monitor_height);
    }
    let recommended = recommended_resolution_for_hardware(hw);
    if is_ultrawide_resolution(recommended) {
        "2560x1440"
    } else {
        recommended
    }
}

/// The output pixel ceiling below 10 GiB VRAM: 1080p, or 1440p with the
/// experimental override.
fn low_vram_max_pixels(unlock_1440p_low_vram: bool) -> u64 {
    if unlock_1440p_low_vram {
        2560 * 1440
    } else {
        1920 * 1080
    }
}

/// The VRAM floor of the experimental 1440p override: the 8 GB class
/// (an "8 GB" card reports ~7.9-8 GiB). 6 GB cards (RTX 2060 / 3050 6 GB)
/// stay at 1080p whatever the override says.
const LOW_VRAM_1440P_LEAST_GIB: f64 = 7.5;

/// Whether this GPU is in the class the experimental 1440p override is for:
/// a low-VRAM GPU (< 10 GiB) with at least [`LOW_VRAM_1440P_LEAST_GIB`].
pub fn low_vram_1440p_class(hw: &HardwareProbe) -> bool {
    hw.is_low_vram_gpu() && hw.vram_gib() >= LOW_VRAM_1440P_LEAST_GIB
}

/// Whether this GPU can use the experimental 1440p override at all: it is
/// in the 8 GB class ([`low_vram_1440p_class`]) and DLSS or FSR is installed
/// to render below 1440p.
pub fn low_vram_1440p_possible(hw: &HardwareProbe) -> bool {
    low_vram_1440p_class(hw) && ((hw.gpu_vendor == GpuVendor::Nvidia && hw.dlss_present) || hw.fsr_present)
}

fn resolution_pixels(res: &str) -> Option<u64> {
    let (w, h) = res.trim().split_once(['x', 'X'])?;
    w.parse::<u64>().ok()?.checked_mul(h.parse::<u64>().ok()?)
}

/// Returns only verified output resolutions safe for the detected GPU's VRAM.
/// `unlock_1440p_low_vram` (experimental, opt-in) raises the ceiling of the
/// 8 GB class ([`low_vram_1440p_class`]) from 1080p to 1440p;
/// [`sanitize_for_stability`] then enforces upscaling.
pub fn safe_resolution_choices(
    hw: &HardwareProbe,
    unlock_1440p_low_vram: bool,
) -> Vec<(&'static str, &'static str)> {
    let max_pixels: u64 = if hw.is_low_vram_gpu() {
        low_vram_max_pixels(unlock_1440p_low_vram && low_vram_1440p_class(hw))
    } else if hw.is_ultra_vram_gpu() || hw.vram_gib() >= 14.0 {
        3840 * 2160
    } else {
        2560 * 1440
    };
    RESOLUTION_CHOICES
        .iter()
        .copied()
        .filter(|&(val, _)| {
            val == "default" || resolution_pixels(val).is_some_and(|px| px <= max_pixels)
        })
        .collect()
}

/// Returns only upscalers supported and present on the detected GPU.
pub fn safe_upscaler_choices(hw: &HardwareProbe) -> Vec<(&'static str, &'static str)> {
    let mut out = vec![("default", "Auto (Best for GPU)")];
    if hw.gpu_vendor == GpuVendor::Nvidia && hw.dlss_present {
        out.push(("dlss", "NVIDIA DLSS"));
    }
    if hw.fsr_present {
        out.push(("fsr", "AMD FSR (FSR 4 / 3.1)"));
    }
    out.push(("off", "Off (Title Built-in)"));
    out
}

/// Returns upscaler scale modes safe for the detected GPU (`Native` hidden below 10 GiB VRAM).
pub fn safe_upscaler_mode_choices(hw: &HardwareProbe) -> Vec<(&'static str, &'static str)> {
    UPSCALER_MODE_CHOICES
        .iter()
        .copied()
        .filter(|&(val, _)| !(hw.is_low_vram_gpu() && val.eq_ignore_ascii_case("native")))
        .collect()
}

/// Returns only frame-generator backends actually supported and present on this GPU.
pub fn safe_frame_generator_choices(hw: &HardwareProbe) -> Vec<(&'static str, &'static str)> {
    let mut out = vec![("default", "Auto (Best Available)")];
    if hw.gpu_vendor == GpuVendor::Nvidia && hw.dlss_fg_present {
        out.push(("dlss", "NVIDIA DLSS FG"));
    }
    if hw.fsr_present {
        out.push(("fsr", "AMD FSR FG"));
    }
    out.push(("mvfg", "MVFG (Built-in, any GPU)"));
    out
}

/// Enforces hard stability guardrails across `LauncherConfig` and `GraphicsSettings` so
/// legacy configs or unsupported combinations cannot cause VRAM/commit/driver crashes.
/// Returns human-readable notes for any setting that was auto-repaired.
pub fn sanitize_for_stability(
    hw: &HardwareProbe,
    cfg: &mut LauncherConfig,
    gfx: &mut GraphicsSettings,
) -> Vec<String> {
    guard_settings(hw, cfg, gfx, false)
}

/// Retain explicit Series S choices from the player's own file at a known small output.
/// Imports, profile changes and the experimental 1440p mode still use strict limits.
fn player_scale_and_detail(hw: &HardwareProbe, cfg: &LauncherConfig, gfx: &GraphicsSettings) -> bool {
    hw.is_low_vram_gpu() && hw.gpu_warning.is_none() && hw.vram_bytes != 0
        && cfg.console == ConsoleProfile::SeriesS && !incompatible_preset(hw, cfg)
        && !gfx.use_custom_resolution
        && resolution_pixels(&gfx.resolution).is_some_and(|px| (1..=1920 * 1080).contains(&px))
        && RESOLUTION_CHOICES.iter().any(|&(res, _)| res == gfx.resolution)
}

/// An explicit change in the game menu takes precedence over a preset upgrade.
/// Absent keys read as default and are not evidence of such a change.
pub fn detach_custom_series_s(hw: &HardwareProbe, cfg: &mut LauncherConfig, gfx: &GraphicsSettings) -> bool {
    let Some(preset) = cfg.active_preset else { return false };
    if !player_scale_and_detail(hw, cfg, gfx) {
        return false;
    }
    let mut expected = GraphicsSettings::default();
    apply_preset(preset, hw, &mut cfg.clone(), &mut expected);
    if (gfx.upscaler_mode != "default" && gfx.upscaler_mode != expected.upscaler_mode)
        || (gfx.texture_detail != "default" && gfx.texture_detail != expected.texture_detail)
    {
        cfg.active_preset = None;
        cfg.preset_waits_for_dlss = false;
        return true;
    }
    false
}

pub fn guard_player_settings(
    hw: &HardwareProbe,
    cfg: &mut LauncherConfig,
    gfx: &mut GraphicsSettings,
) -> Vec<String> {
    guard_settings(hw, cfg, gfx, player_scale_and_detail(hw, cfg, gfx))
}

// Legend[FAC] (FiXaFAiL): one deliberate choice owns both the profile and
// streaming policy. Only a user action sets defaults, never a later save.
pub fn select_small_card_profile(
    original: bool, hw: &HardwareProbe, cfg: &mut LauncherConfig, gfx: &mut GraphicsSettings,
) {
    if !hw.is_low_vram_gpu() || hw.gpu_warning.is_some() {
        return;
    }
    cfg.original_on_small_card = original;
    cfg.unlock_1440p_low_vram = false;
    cfg.preset_waits_for_dlss = false;
    cfg.active_preset = None;
    if original {
        cfg.console = ConsoleProfile::SeriesX;
        cfg.max_texture_dim = MaxTextureDim::Off;
        gfx.upscaler_mode = "quality".to_owned();
        gfx.texture_detail = "full".to_owned();
        if cfg.engine_lowest {
            gfx.engine_lowest = EngineLowest::Clear;
            cfg.engine_lowest = false;
        }
    } else {
        apply_preset(HardwarePreset::AutoRecommended, hw, cfg, gfx);
    }
}
fn guard_settings(
    hw: &HardwareProbe,
    cfg: &mut LauncherConfig,
    gfx: &mut GraphicsSettings,
    allow_tuning: bool,
) -> Vec<String> {
    let mut fixes = Vec::new();

    if incompatible_preset(hw, cfg) {
        cfg.active_preset = None;
        cfg.preset_waits_for_dlss = false;
        fixes.push("Incompatible preset cleared, individual settings kept".to_owned());
    }

    // 1. Always keep VRAM budget automatic and FPS-hurting GPU timestamp diagnostics off.
    if cfg.card_budget != CardBudget::Auto {
        cfg.card_budget = CardBudget::Auto;
        fixes.push("VRAM budget reset to Auto".to_owned());
    }
    if cfg.card_times_diag {
        cfg.card_times_diag = false;
        fixes.push("GPU timing diagnostics disabled".to_owned());
    }

    // 2. Never keep tens of thousands of graphics PSOs resident in commit memory.
    if !gfx.keep_graphics_pipelines.eq_ignore_ascii_case("off")
        && !gfx.keep_graphics_pipelines.eq_ignore_ascii_case("default")
    {
        gfx.keep_graphics_pipelines = "off".to_owned();
        fixes.push("keep_graphics_pipelines locked Off (prevents commit crashes)".to_owned());
    }

    // 3. Disallow fragile arbitrary custom resolutions.
    if gfx.use_custom_resolution {
        gfx.use_custom_resolution = false;
        gfx.custom_resolution.clear();
        gfx.resolution = recommended_resolution_for_hardware(hw).to_owned();
        fixes.push(format!("custom resolution replaced with safe {}", gfx.resolution));
    }

    // On small adapters the player can select the original profile instead.
    let protected = hw.is_low_vram_gpu() && !cfg.original_on_small_card;
    if hw.is_low_vram_gpu() {
        let profile = if protected { ConsoleProfile::SeriesS } else { ConsoleProfile::SeriesX };
        if cfg.console != profile {
            cfg.console = profile;
            fixes.push(format!("Small card profile restored to {}", profile.label()));
        }
    }
    if protected {
        if resolution_pixels(&gfx.resolution)
            .is_some_and(|px| px > low_vram_max_pixels(cfg.unlock_1440p_low_vram && low_vram_1440p_class(hw)))
        {
            gfx.resolution = "1920x1080".to_owned();
            fixes.push("Resolution clamped to 1920x1080 below 10 GiB VRAM".to_owned());
        }
        if !allow_tuning && gfx.upscaler_mode.eq_ignore_ascii_case("native") {
            gfx.upscaler_mode = "balanced".to_owned();
            fixes.push("Upscaler mode changed from Native to Balanced below 10 GiB VRAM".to_owned());
        }
        if (!allow_tuning && gfx.texture_detail.eq_ignore_ascii_case("full"))
            || gfx.texture_detail.eq_ignore_ascii_case("default")
        {
            gfx.texture_detail = "1 level down".to_owned();
            fixes.push("Texture detail set to High (1 level down) below 10 GiB VRAM".to_owned());
        }
    } else if resolution_pixels(&gfx.resolution).is_some_and(|px| px > 3840 * 2160) {
        gfx.resolution = recommended_resolution_for_hardware(hw).to_owned();
        fixes.push(format!("Resolution clamped to {}", gfx.resolution));
    }

    // 5. Upscaler backend sanity (prevent DLSS on AMD/Intel or missing DittoSR).
    let preferred_upscaler = match hw.gpu_vendor {
        GpuVendor::Nvidia if hw.dlss_present => "dlss",
        GpuVendor::Amd | GpuVendor::Intel if hw.fsr_present => "fsr",
        _ if hw.fsr_present => "fsr",
        _ => "default",
    };
    let upscaler_valid = match gfx.upscaler.to_ascii_lowercase().as_str() {
        "default" | "off" => true,
        "dlss" => hw.gpu_vendor == GpuVendor::Nvidia && hw.dlss_present,
        "fsr" => hw.fsr_present,
        _ => false,
    };
    if !upscaler_valid {
        gfx.upscaler = preferred_upscaler.to_owned();
        fixes.push(format!("Upscaler auto-selected: {}", gfx.upscaler));
    }

    // 5b. Experimental 1440p below 10 GiB VRAM: only while DLSS / FSR renders at
    //     Performance or below, and without frame generation's extra buffers.
    if protected && resolution_pixels(&gfx.resolution).is_some_and(|px| px > 1920 * 1080) {
        if !low_vram_1440p_possible(hw) {
            gfx.resolution = "1920x1080".to_owned();
            fixes.push("1440p below 10 GiB VRAM needs DLSS or FSR: resolution kept at 1920x1080".to_owned());
        } else {
            // Step 5 left a valid backend; "default" picks DLSS, else FSR.
            if gfx.upscaler.eq_ignore_ascii_case("off") {
                gfx.upscaler = preferred_upscaler.to_owned();
                fixes.push(format!("Upscaler {} enabled for 1440p below 10 GiB VRAM", gfx.upscaler));
            }
            let mode = gfx.upscaler_mode.to_ascii_lowercase();
            // An unspecified mode now requests Quality. Keep this opt-in at its tested ceiling.
            if !matches!(mode.as_str(), "performance" | "ultra performance") {
                gfx.upscaler_mode = "performance".to_owned();
                fixes.push("Upscaler mode set to Performance for 1440p below 10 GiB VRAM".to_owned());
            }
            if crate::launcher::frame_generation_active(&gfx.frame_generation) {
                gfx.frame_generation = "off".to_owned();
                fixes.push("Frame Generation off for 1440p below 10 GiB VRAM".to_owned());
            }
        }
    }

    // 6. Frame Generation & backend sanity (remove missing backends; clamp the
    //    factor to what this GPU + backend supports: 3x/4x only on RTX 50).
    let fg_backend_valid = match gfx.frame_generator.to_ascii_lowercase().as_str() {
        "default" | "mvfg" => true,
        "dlss" => hw.gpu_vendor == GpuVendor::Nvidia && hw.dlss_fg_present,
        "fsr" => hw.fsr_present,
        _ => false,
    };
    if !fg_backend_valid {
        gfx.frame_generator = "default".to_owned();
        fixes.push("Frame Generator reset to Auto".to_owned());
    }
    let fg = gfx.frame_generation.to_ascii_lowercase();
    if !matches!(fg.as_str(), "default" | "off") {
        let max = max_frame_generation(hw, &gfx.frame_generator);
        match frame_generation_factor(&fg) {
            Some(n) if n <= max => {}
            Some(_) if max > 2 => {
                gfx.frame_generation = format!("{max}x");
                fixes.push(format!("Frame Generation clamped to {max}x (RTX 50 DLSS MFG maximum)"));
            }
            _ => {
                gfx.frame_generation = "2x".to_owned();
                fixes.push("Frame Generation clamped to stable 2x".to_owned());
            }
        }
    }

    // 7. Reflex is NVIDIA-only.
    if hw.gpu_vendor != GpuVendor::Nvidia && !gfx.reflex.eq_ignore_ascii_case("default") {
        gfx.reflex = "default".to_owned();
        fixes.push("NVIDIA Reflex reset on non-NVIDIA GPU".to_owned());
    }

    // 8. RT local shadow tiers above Low/Default add significant BVH/atlas pressure on <= 8 GB GPUs.
    if protected
        && !gfx.rt_local_shadows.eq_ignore_ascii_case("default")
        && !gfx.rt_local_shadows.eq_ignore_ascii_case("low")
    {
        gfx.rt_local_shadows = "default".to_owned();
        fixes.push("RT local shadows reset to default below 10 GiB VRAM".to_owned());
    }

    fixes
}

/// A saved preset may belong to a different adapter. Preserve individual settings
/// as a custom profile instead of applying an incompatible preset on migration.
fn incompatible_preset(hw: &HardwareProbe, cfg: &LauncherConfig) -> bool {
    hw.gpu_warning.is_none() && hw.vram_bytes != 0
        && cfg.active_preset.is_some_and(|p| {
            (hw.is_low_vram_gpu() && cfg.original_on_small_card) || !p.available(hw) || p.console(hw) != cfg.console
        })
}

/// Picks the initial first-run preset for a fresh installation on `hw`:
/// `>= 20 GB` GPUs (`is_ultra_vram_gpu`) start on `Legend Series X Pro`
/// (`HighQualitySeriesX1440p`); smaller GPUs start on their hardware-specific Auto preset
/// (`AutoRecommended`).
pub fn default_preset_for_hardware(hw: &HardwareProbe) -> HardwarePreset {
    if hw.is_ultra_vram_gpu() {
        HardwarePreset::HighQualitySeriesX1440p
    } else {
        HardwarePreset::AutoRecommended
    }
}

/// Re-applies the active built-in preset when a newer Legend release bumped
/// [`crate::config::CURRENT_PRESET_REVISION`], keeping personal settings
/// (language, HUD, exposure, paths, HDR, intro/DoF/tearing) intact.
/// Never touches custom configurations (`cfg.active_preset == None`).
pub fn migrate_active_preset_if_needed(
    hw: &HardwareProbe,
    cfg: &mut LauncherConfig,
    gfx: &mut GraphicsSettings,
) -> Option<HardwarePreset> {
    let preset = cfg.active_preset?;
    if !preset.available(hw) || incompatible_preset(hw, cfg) {
        return None;
    }
    if cfg.active_preset_revision >= crate::config::CURRENT_PRESET_REVISION {
        return None;
    }
    apply_preset(preset, hw, cfg, gfx);
    cfg.active_preset_revision = crate::config::CURRENT_PRESET_REVISION;
    Some(preset)
}

/// Gives the active preset its DLSS once the files are there: where they were missing it took the
/// upscaler for cards without DLSS. Only what that changes is set, and only where it still is as the
/// preset left it: the game's own menu writes the same file, and what the player picked there stays.
/// So does an upscaler picked while DLSS was there. True if a setting changed.
///
/// Without the files it notes that the preset waits for them. Their arrival does not end the wait
/// here: the caller ends it once what this changed is saved ([`preset_dlss_wait_over`]).
pub fn give_preset_dlss(hw: &HardwareProbe, cfg: &mut LauncherConfig, gfx: &mut GraphicsSettings) -> bool {
    let Some(preset) = cfg.active_preset.filter(|p| p.available(hw) && hw.gpu_vendor == GpuVendor::Nvidia) else {
        return false;
    };
    if !hw.dlss_present {
        cfg.preset_waits_for_dlss = true;
        return false;
    }
    if !cfg.preset_waits_for_dlss {
        return false;
    }
    let preset_sets = |dlss_present| {
        let (mut cfg, mut gfx) = (cfg.clone(), gfx.clone());
        apply_preset(preset, &HardwareProbe { dlss_present, ..hw.clone() }, &mut cfg, &mut gfx);
        gfx
    };
    let (without, with) = (preset_sets(false), preset_sets(true));
    if gfx.upscaler != without.upscaler {
        return false;
    }
    gfx.upscaler = with.upscaler;
    if gfx.upscaler_sharpening == without.upscaler_sharpening {
        gfx.upscaler_sharpening = with.upscaler_sharpening;
    }
    true
}

/// Whether the active preset waited for DLSS and the files are there now: then the wait is over,
/// whether [`give_preset_dlss`] changes a setting or the player picked another upscaler meanwhile.
pub fn preset_dlss_wait_over(hw: &HardwareProbe, cfg: &LauncherConfig) -> bool {
    cfg.preset_waits_for_dlss
        && cfg.active_preset.is_some()
        && hw.gpu_vendor == GpuVendor::Nvidia
        && hw.dlss_present
}

/// `[untested]` quality keys whose `ultra` tier needs more of the title's
/// render-target pool ([`render_target_pool_is_large`] says how large it is).
pub const RENDER_TARGET_POOL_ULTRA_KEYS: &[&str] = &[
    "local_shadow_quality",
    "directional_shadow_quality",
    "rt_local_shadows",
    "rt_directional_shadows",
    "global_illumination_quality",
    "reflection_quality",
    "volumetrics_quality",
];

/// Whether the runtime gives the title 2,560 MiB for its render targets instead of
/// 2,048: exactly 3840x2160 on the Series X profile with 16 GB of card memory or more
/// (`render_target_pages` in `apps/larp/src/hooks.rs`). The whole Ultra set needs
/// 2,360 MiB there.
fn render_target_pool_is_large(gfx: &GraphicsSettings, console: ConsoleProfile, vram_bytes: u64) -> bool {
    console == ConsoleProfile::SeriesX
        && gfx.effective_resolution().trim().eq_ignore_ascii_case("3840x2160")
        && vram_bytes >= 16_000_000_000
}

/// Returns `true` when native 4K+ output (`upscaler = off` or `upscaler_mode = native`
/// at `>= 3840x2160`) is combined with multiple `ultra` quality overrides, which
/// can exceed the 2,048 MiB render-target pool. Not where the runtime makes the
/// pool large enough for it ([`render_target_pool_is_large`]).
pub fn native_4k_ultra_pool_warning(
    gfx: &GraphicsSettings,
    ini: &SettingsIniFile,
    console: ConsoleProfile,
    vram_bytes: u64,
) -> bool {
    let Some(px) = resolution_pixels(gfx.effective_resolution()) else {
        return false;
    };
    if px < 3840 * 2160 || render_target_pool_is_large(gfx, console, vram_bytes) {
        return false;
    }
    let is_native = gfx.upscaler.eq_ignore_ascii_case("off")
        || gfx.upscaler_mode.eq_ignore_ascii_case("native");
    if !is_native {
        return false;
    }
    let ultra_count = RENDER_TARGET_POOL_ULTRA_KEYS
        .iter()
        .filter(|&&key| {
            if key == "rt_local_shadows" {
                gfx.rt_local_shadows.eq_ignore_ascii_case("ultra")
            } else {
                ini.get(key)
                    .is_some_and(|v| v.trim().eq_ignore_ascii_case("ultra"))
            }
        })
        .count();
    ultra_count >= 2
}

/// Applies a hardware-aware preset to both `LauncherConfig` and `GraphicsSettings`
/// and passes the result through [`sanitize_for_stability`].
pub fn apply_preset(
    preset: HardwarePreset,
    hw: &HardwareProbe,
    cfg: &mut LauncherConfig,
    gfx: &mut GraphicsSettings,
) {
    if !preset.available(hw) || (hw.is_low_vram_gpu() && cfg.original_on_small_card) {
        return;
    }
    let preferred_upscaler = match hw.gpu_vendor {
        GpuVendor::Nvidia if hw.dlss_present => "dlss",
        GpuVendor::Amd | GpuVendor::Intel if hw.fsr_present => "fsr",
        _ if hw.fsr_present => "fsr",
        _ => "default",
    };

    gfx.use_custom_resolution = false;
    gfx.custom_resolution.clear();
    cfg.unlock_1440p_low_vram = false;
    cfg.display_mode = crate::config::DisplayMode::Borderless;
    cfg.card_budget = CardBudget::Auto;
    cfg.card_times_diag = false;
    gfx.keep_graphics_pipelines = "off".to_owned();
    gfx.rt_local_shadows = "default".to_owned();
    // Only levels this preset set itself are given back; the player's own stay.
    gfx.engine_lowest = match (preset, cfg.engine_lowest) {
        (HardwarePreset::MaxFps, _) => EngineLowest::Set,
        (_, true) => EngineLowest::Clear,
        (_, false) => EngineLowest::Keep,
    };
    cfg.engine_lowest = preset == HardwarePreset::MaxFps;
    cfg.preset_waits_for_dlss = hw.gpu_vendor == GpuVendor::Nvidia && !hw.dlss_present;

    cfg.active_preset = Some(preset);
    cfg.console = preset.console(hw);
    match preset {
        HardwarePreset::AutoRecommended => {
            let vram_gib = hw.vram_gib();
            cfg.frame_rate_cap = recommended_fps_cap_for_monitor(hw.monitor_hz).to_owned();
            gfx.upscaler = preferred_upscaler.to_owned();
            gfx.frame_generation = "off".to_owned();
            gfx.frame_generator = "default".to_owned();
            gfx.motion_blur = "off".to_owned();
            gfx.reflex = if hw.gpu_vendor == GpuVendor::Nvidia {
                "on".to_owned()
            } else {
                "default".to_owned()
            };

            if hw.is_low_vram_gpu() {
                gfx.resolution = recommended_resolution_for_hardware(hw).to_owned();
                gfx.upscaler_mode = if vram_gib <= 6.5 {
                    "performance".to_owned()
                } else {
                    "balanced".to_owned()
                };
                gfx.texture_detail = "1 level down".to_owned();
                gfx.upscaler_sharpening = if preferred_upscaler == "dlss" {
                    "off".to_owned()
                } else {
                    "0.2".to_owned()
                };
                cfg.max_texture_dim = MaxTextureDim::Auto;
            } else {
                gfx.resolution = recommended_resolution_for_hardware(hw).to_owned();
                gfx.upscaler_mode = "quality".to_owned();
                gfx.texture_detail = "full".to_owned();
                gfx.upscaler_sharpening = if preferred_upscaler == "dlss" {
                    "off".to_owned()
                } else {
                    "0.2".to_owned()
                };
                cfg.max_texture_dim = MaxTextureDim::Auto;
            }
        }
        HardwarePreset::HighQualitySeriesX1440p => {
            cfg.frame_rate_cap = recommended_fps_cap_for_monitor(hw.monitor_hz).to_owned();
            gfx.resolution = recommended_resolution_for_hardware(hw).to_owned();
            gfx.upscaler = preferred_upscaler.to_owned();
            gfx.upscaler_mode = "ultra quality".to_owned();
            gfx.upscaler_sharpening = if preferred_upscaler == "dlss" {
                "off".to_owned()
            } else {
                "0.2".to_owned()
            };
            gfx.texture_detail = "full".to_owned();
            // The Pro preset is gated on the 16 GB class checked in G20.
            gfx.rt_local_shadows = "high".to_owned();
            cfg.max_texture_dim = MaxTextureDim::Auto;
            gfx.motion_blur = "off".to_owned();
            gfx.frame_generation = "off".to_owned();
            gfx.frame_generator = "default".to_owned();
            gfx.reflex = if hw.gpu_vendor == GpuVendor::Nvidia {
                "on".to_owned()
            } else {
                "default".to_owned()
            };
        }
        HardwarePreset::Vram8GbSafeSeriesS => {
            cfg.frame_rate_cap = "60".to_owned();
            gfx.resolution = "1920x1080".to_owned();
            gfx.upscaler = preferred_upscaler.to_owned();
            gfx.upscaler_mode = "balanced".to_owned();
            gfx.upscaler_sharpening = if preferred_upscaler == "dlss" {
                "off".to_owned()
            } else {
                "0.2".to_owned()
            };
            gfx.texture_detail = "1 level down".to_owned();
            cfg.max_texture_dim = MaxTextureDim::Px1024;
            gfx.audio_buffer = "safe".to_owned();
            gfx.motion_blur = "off".to_owned();
            gfx.frame_generation = "off".to_owned();
            gfx.frame_generator = "default".to_owned();
            gfx.reflex = if hw.gpu_vendor == GpuVendor::Nvidia {
                "on".to_owned()
            } else {
                "default".to_owned()
            };
        }
        HardwarePreset::LowLatency | HardwarePreset::MaxFps | HardwarePreset::Performance => {
            let max_fps = preset == HardwarePreset::MaxFps;
            gfx.texture_detail = if hw.is_low_vram_gpu() {
                "1 level down".to_owned()
            } else {
                "full".to_owned()
            };
            if max_fps {
                gfx.rt_local_shadows = "low".to_owned();
            }
            cfg.max_texture_dim = MaxTextureDim::Auto;
            cfg.frame_rate_cap = if hw.monitor_hz >= 120 {
                recommended_fps_cap_for_monitor(hw.monitor_hz).to_owned()
            } else {
                "144".to_owned()
            };
            gfx.resolution = if hw.is_low_vram_gpu() {
                "1920x1080".to_owned()
            } else {
                recommended_resolution_for_hardware(hw).to_owned()
            };
            gfx.upscaler = preferred_upscaler.to_owned();
            gfx.upscaler_mode = "performance".to_owned();
            gfx.upscaler_sharpening = if preferred_upscaler == "dlss" {
                "off".to_owned()
            } else {
                "0.3".to_owned()
            };
            gfx.reflex = if hw.gpu_vendor == GpuVendor::Nvidia {
                "boost".to_owned()
            } else {
                "default".to_owned()
            };
            gfx.frame_generation = "off".to_owned();
            gfx.frame_generator = "default".to_owned();
            gfx.motion_blur = "off".to_owned();
        }
    }

    let _ = sanitize_for_stability(hw, cfg, gfx);
}

/// The keys of `settings.ini` that [`apply_preset`] sets for `preset`, whatever they were before.
/// A save after it writes them as it set them, also over a value the launcher does not offer and
/// reads as `default`, which a preset may set too; every other key stays as the file has it.
/// ([`ENGINE_LOWEST_KEYS`] are not among them: what a preset does with them is written as `low` or
/// `default` where it changes them, see [`EngineLowest`].)
pub fn preset_keys(preset: HardwarePreset) -> Vec<&'static str> {
    let mut keys = vec![
        "resolution",
        "upscaler",
        "upscaler_mode",
        "upscaler_sharpening",
        "texture_detail",
        "reflex",
        "frame_generation",
        "frame_generator",
        "motion_blur",
        "keep_graphics_pipelines",
        "rt_local_shadows",
    ];
    if preset == HardwarePreset::Vram8GbSafeSeriesS {
        keys.push("audio_buffer");
    }
    keys
}

/// Layer-owned `[layer]` keys recognized in `settings.ini` (mirroring
/// `larp_hle::settings::LAYER_KEYS`).
pub const LAYER_KEYS: &[&str] = &[
    "pipeline_cache_dir",
    "keep_graphics_pipelines",
    "audio_buffer",
    "audio_reverb",
];

/// Non-default `[untested]` override count at which any GPU is warned that
/// `settings.ini` looks like a bulk dump from another build or preset.
pub const BULK_UNTESTED_WARN_THRESHOLD: usize = 10;

/// `[untested]` keys that directly affect texture streaming, VRAM pool pressure,
/// mip bias, or ray-tracing memory on `<= 8 GB` GPUs (exact root causes of
/// sharp/blurry texture flickering and pool thrashing when copied from other builds).
pub const LOW_VRAM_RISKY_UNTESTED_KEYS: &[&str] = &[
    "people_texture_limit",
    "people_props_texture_limit",
    "vehicle_texture_limit",
    "weapon_texture_limit",
    "texture_quality",
    "texture_streaming_quality",
    "texture_level_bias",
    "texture_upgrades_a_frame",
    "decoration_texture_shift",
    "deepsurface_quality",
    "hair_gpu_memory_budget",
    "bvh_quality",
    "rt_dynamic_shadows",
    "rt_local_shadows",
    "rt_directional_shadows",
    "rt_lod_light_shadows",
    "vehicle_hd_count",
];

/// Whether `canonical_key` (a lowercase `larp_game::settings::Page::Untested`
/// key) can directly destabilize texture streaming or VRAM pools on `<= 8 GB` GPUs.
pub fn is_low_vram_risky_untested_key(canonical_key: &str) -> bool {
    canonical_key.starts_with("texture_distance_")
        || LOW_VRAM_RISKY_UNTESTED_KEYS.contains(&canonical_key)
}

/// Result of inspecting the active `settings.ini` for foreign keys from other
/// builds or risky `[untested]` overrides. Pure and read-only.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct SettingsIniAudit {
    /// Keys not recognized by Legend's runtime (`SETTINGS`, `RENAMED_KEYS`, or `LAYER_KEYS`).
    pub unknown_keys: Vec<String>,
    /// Recognized `[untested]` keys set to a non-`default` value.
    pub untested_overrides: Vec<String>,
    /// Subset of `untested_overrides` that stress texture streaming / VRAM on `<= 8 GB` GPUs.
    pub low_vram_risky_overrides: Vec<String>,
}

impl SettingsIniAudit {
    /// True when `settings.ini` contains foreign unknown keys, low-VRAM risky
    /// `[untested]` overrides (on `<= 8 GB` GPUs), or a bulk `[untested]` dump.
    pub fn needs_attention(&self) -> bool {
        !self.unknown_keys.is_empty()
            || !self.low_vram_risky_overrides.is_empty()
            || self.untested_overrides.len() >= BULK_UNTESTED_WARN_THRESHOLD
    }

    /// Compact one-line summary for the Play tab alert card.
    pub fn short_summary(&self) -> String {
        let mut parts = Vec::new();
        if !self.unknown_keys.is_empty() {
            parts.push(format!("{} foreign key(s)", self.unknown_keys.len()));
        }
        if !self.low_vram_risky_overrides.is_empty() {
            parts.push(format!(
                "{} risky <=8 GB texture/VRAM override(s)",
                self.low_vram_risky_overrides.len()
            ));
        } else if !self.untested_overrides.is_empty() {
            parts.push(format!("{} [untested] override(s)", self.untested_overrides.len()));
        }
        if parts.is_empty() {
            "settings.ini looks clean.".to_owned()
        } else {
            format!(
                "{} — may cause stutter or texture flicker.",
                parts.join(" · ")
            )
        }
    }

    /// Compact comma-separated preview of flagged keys for tooltips and the review modal.
    pub fn preview_keys(&self, max_items: usize) -> String {
        let all: Vec<&str> = self
            .unknown_keys
            .iter()
            .chain(self.low_vram_risky_overrides.iter())
            .chain(
                self.untested_overrides
                    .iter()
                    .filter(|k| !self.low_vram_risky_overrides.contains(k)),
            )
            .map(String::as_str)
            .collect();
        if all.is_empty() || max_items == 0 {
            return String::new();
        }
        let shown = all.len().min(max_items);
        let mut out = all[..shown].join(", ");
        if all.len() > shown {
            out.push_str(&format!(" (+{} more)", all.len() - shown));
        }
        out
    }
}

/// Inspects `ini` against Legend's runtime setting table (`larp_game::settings`)
/// and `[layer]` keys without modifying any file.
pub fn audit_settings_ini(ini: &SettingsIniFile, hw: &HardwareProbe) -> SettingsIniAudit {
    use larp_game::settings::{LUT_KEY, Page, SETTINGS, renamed_key};

    let mut audit = SettingsIniAudit::default();
    let low_vram = hw.is_low_vram_gpu();

    for (key, value) in ini.entries() {
        let lower = key.to_ascii_lowercase();
        if lower == LUT_KEY || LAYER_KEYS.iter().any(|k| *k == lower) {
            continue;
        }
        let canonical = renamed_key(&lower).unwrap_or(lower.as_str());
        match SETTINGS.iter().find(|s| s.key.eq_ignore_ascii_case(canonical)) {
            None => audit.unknown_keys.push(key),
            Some(setting) if setting.page == Page::Picture => {}
            Some(setting) => {
                let v = value.trim();
                // The lowest levels of `Legend Max FPS` need less memory, not more.
                let max_fps_level = v.eq_ignore_ascii_case("low")
                    && (setting.key == "rt_local_shadows" || ENGINE_LOWEST_KEYS.contains(&setting.key));
                if !v.is_empty() && !v.eq_ignore_ascii_case("default") && !max_fps_level {
                    audit.untested_overrides.push(setting.key.to_owned());
                    if low_vram && is_low_vram_risky_untested_key(setting.key) {
                        audit.low_vram_risky_overrides.push(setting.key.to_owned());
                    }
                }
            }
        }
    }

    audit
}

#[cfg(test)]
mod tests {

    #[test]
    fn rename_retries_transient_errors_only() {
        use std::io::ErrorKind;
        for (kind, failures, expected_retries, expect_ok) in [
            (ErrorKind::PermissionDenied, 20, 20, true),
            (ErrorKind::PermissionDenied, 21, 20, false),
            (ErrorKind::InvalidInput, 1, 0, false),
        ] {
            let (mut attempts, mut waits) = (0u32, 0u32);
            let res = retry_rename(
                Path::new("settings.ini.new"),
                Path::new("settings.ini"),
                |_, _| {
                    attempts += 1;
                    if attempts <= failures {
                        Err(std::io::Error::from(kind))
                    } else {
                        Ok(())
                    }
                },
                |d| {
                    assert_eq!(d, std::time::Duration::from_millis(25));
                    waits += 1;
                },
            );
            assert_eq!(attempts, expected_retries + 1);
            assert_eq!(waits, expected_retries);
            assert_eq!(res.is_ok(), expect_ok);
        }
        #[cfg(windows)]
        for raw in [32, 33] {
            let (mut attempts, mut waits) = (0u32, 0u32);
            let res = retry_rename(
                Path::new("settings.ini.new"),
                Path::new("settings.ini"),
                |_, _| {
                    attempts += 1;
                    if attempts <= 3 {
                        Err(std::io::Error::from_raw_os_error(raw))
                    } else {
                        Ok(())
                    }
                },
                |d| {
                    assert_eq!(d, std::time::Duration::from_millis(25));
                    waits += 1;
                },
            );
            assert!(res.is_ok(), "raw os error {raw} must retry");
            assert_eq!(waits, 3);
            assert_eq!(attempts, 4);
        }
    }

    use super::*;

    #[test]
    fn round_trip_preserves_comments_unknown_sections_and_inline_notes() {
        let original = concat!(
            "; Header comment\n",
            "[picture]\n",
            "resolution = 1920x1080 ; my display\n",
            "upscaler = fsr # switched from title\n",
            "custom_unknown_picture_key = keep_me\n",
            "\n",
            "[untested]\n",
            "water_quality = high ; keep untouched\n",
            "\n",
            "[custom_user_section]\n",
            "note = hello world\n",
            "\n",
            "[layer]\n",
            "pipeline_cache_dir = \"D:\\My #1 cache\\pso\" ; quoted hash\n",
            "keep_graphics_pipelines = default\n",
        );

        let mut ini = SettingsIniFile::parse(original);
        let mut gfx = GraphicsSettings::from_ini(&ini);
        assert_eq!(gfx.resolution, "1920x1080");
        assert_eq!(gfx.upscaler, "fsr");
        assert_eq!(gfx.pipeline_cache_dir, r"D:\My #1 cache\pso");

        gfx.resolution = "2560x1440".to_owned();
        gfx.upscaler = "dlss".to_owned();
        gfx.upscaler_mode = "quality".to_owned();
        gfx.texture_detail = "1 level down".to_owned();
        gfx.apply_to_ini(&mut ini);

        let written = ini.to_text();
        assert!(written.contains("; Header comment"));
        assert!(written.contains("resolution = 2560x1440 ; my display"));
        assert!(written.contains("upscaler = dlss # switched from title"));
        assert!(written.contains("custom_unknown_picture_key = keep_me"));
        assert!(written.contains("[untested]\nwater_quality = high ; keep untouched"));
        assert!(written.contains("[custom_user_section]\nnote = hello world"));
        assert!(written.contains("pipeline_cache_dir = \"D:\\My #1 cache\\pso\" ; quoted hash"));
        assert!(written.contains("texture_detail = 1 level down"));

        let reparsed = SettingsIniFile::parse(&written);
        let gfx2 = GraphicsSettings::from_ini(&reparsed);
        assert_eq!(gfx2.resolution, "2560x1440");
        assert_eq!(gfx2.upscaler, "dlss");
        assert_eq!(gfx2.upscaler_mode, "quality");
        assert_eq!(gfx2.texture_detail, "1 level down");
        assert_eq!(gfx2.pipeline_cache_dir, r"D:\My #1 cache\pso");
        assert_eq!(reparsed.entries_map().get("water_quality").map(String::as_str), Some("high"));
    }

    #[test]
    fn decodes_utf16_le_and_utf8_bom_settings_ini() {
        let mut utf16 = vec![0xFF, 0xFE];
        utf16.extend("[picture]\r\nupscaler = dlss\r\n".encode_utf16().flat_map(u16::to_le_bytes));
        let ini = SettingsIniFile::parse(&SettingsIniFile::decode_bytes(&utf16));
        assert_eq!(ini.get("upscaler").as_deref(), Some("dlss"));

        let bom = "\u{FEFF}[picture]\nreflex = boost\n";
        let ini2 = SettingsIniFile::parse(&SettingsIniFile::decode_bytes(bom.as_bytes()));
        assert_eq!(ini2.get("reflex").as_deref(), Some("boost"));
    }
    #[test]
    fn small_card_original_survives_presets_import_and_reopen() {
        for gb in [6, 8, 9] {
            let hw = HardwareProbe {
                gpu_vendor: GpuVendor::Nvidia, vram_bytes: gb << 30,
                dlss_present: true, ..HardwareProbe::default()
            };
            let (mut cfg, mut gfx) = (LauncherConfig::default(), GraphicsSettings::default());
            apply_preset(default_preset_for_hardware(&hw), &hw, &mut cfg, &mut gfx);
            assert_eq!(cfg.console, ConsoleProfile::SeriesS);
            assert!(!cfg.original_on_small_card);
            select_small_card_profile(true, &hw, &mut cfg, &mut gfx);
            assert_eq!(cfg.console, ConsoleProfile::SeriesX);
            assert_eq!(cfg.max_texture_dim, MaxTextureDim::Off);
            assert_eq!(gfx.upscaler_mode, "quality");
            assert_eq!(gfx.texture_detail, "full");
            let mut cfg: LauncherConfig = serde_json::from_slice(&serde_json::to_vec(&cfg).unwrap()).unwrap();
            for res in ["2560x1440", "3840x2160"] {
                gfx.resolution = res.to_owned();
                gfx.upscaler_mode = "native".to_owned();
                for preset in HardwarePreset::ALL {
                    apply_preset(preset, &hw, &mut cfg, &mut gfx);
                }
                sanitize_for_stability(&hw, &mut cfg, &mut gfx);
                guard_player_settings(&hw, &mut cfg, &mut gfx);
                assert!(cfg.original_on_small_card);
                assert_eq!(cfg.console, ConsoleProfile::SeriesX);
                assert_eq!(gfx.resolution, res);
                assert_eq!(gfx.upscaler_mode, "native");
                assert_eq!(gfx.texture_detail, "full");
            }
            select_small_card_profile(false, &hw, &mut cfg, &mut gfx);
            assert_eq!(cfg.console, ConsoleProfile::SeriesS);
            assert!(!cfg.original_on_small_card);
            assert_eq!(gfx.texture_detail, "1 level down");
        }
    }
    #[test]
    fn safe_choice_filters_hide_unsupported_and_unsafe_options() {
        let hw_8gb_amd = HardwareProbe {
            gpu_vendor: GpuVendor::Amd,
            vram_bytes: 8 * 1024 * 1024 * 1024,
            dlss_present: false,
            dlss_fg_present: false,
            fsr_present: true,
            ..HardwareProbe::default()
        };
        let res = safe_resolution_choices(&hw_8gb_amd, false);
        assert!(res.iter().any(|(v, _)| *v == "1920x1080"));
        assert!(!res.iter().any(|(v, _)| *v == "3840x2160"));
        assert!(!res.iter().any(|(v, _)| *v == "2560x1440"));

        let ups = safe_upscaler_choices(&hw_8gb_amd);
        assert!(ups.iter().any(|(v, _)| *v == "fsr"));
        assert!(!ups.iter().any(|(v, _)| *v == "dlss"));
        assert!(!ups.iter().any(|(v, _)| *v == "dittosr"));

        let modes = safe_upscaler_mode_choices(&hw_8gb_amd);
        assert!(!modes.iter().any(|(v, _)| *v == "native"));

        let fgs = safe_frame_generator_choices(&hw_8gb_amd);
        assert!(fgs.iter().any(|(v, _)| *v == "fsr"));
        assert!(!fgs.iter().any(|(v, _)| *v == "dlss"));
    }

    #[test]
    fn hardware_presets_adapt_to_vram_ram_and_vendor() {
        let hw_8gb_amd = HardwareProbe {
            gpu_name: "AMD Radeon RX 7600".to_owned(),
            gpu_vendor: GpuVendor::Amd,
            vram_bytes: 8 * 1024 * 1024 * 1024,
            ram_bytes: 16 * 1024 * 1024 * 1024,
            monitor_width: 2560,
            monitor_height: 1440,
            monitor_hz: 144,
            dlss_present: false,
            fsr_present: true,
            ..HardwareProbe::default()
        };
        let mut cfg = LauncherConfig::default();
        let mut gfx = GraphicsSettings::default();
        apply_preset(HardwarePreset::AutoRecommended, &hw_8gb_amd, &mut cfg, &mut gfx);
        assert_eq!(cfg.console, ConsoleProfile::SeriesS);
        assert_eq!(gfx.resolution, "1920x1080"); // Clamped to safe 1080p even on 1440p monitor!
        assert_eq!(gfx.upscaler, "fsr");
        assert_eq!(gfx.upscaler_mode, "balanced");
        assert_eq!(gfx.texture_detail, "1 level down");
        assert_eq!(gfx.keep_graphics_pipelines, "off");
        assert_eq!(cfg.frame_rate_cap, "144");

        // Even Quality preset must never push Series X / 1440p on an 8 GB GPU.
        apply_preset(HardwarePreset::HighQualitySeriesX1440p, &hw_8gb_amd, &mut cfg, &mut gfx);
        assert_eq!(cfg.console, ConsoleProfile::SeriesS);
        assert_eq!(gfx.resolution, "1920x1080");
        assert_eq!(gfx.texture_detail, "1 level down");

        let hw_24gb_nv = HardwareProbe {
            gpu_name: "NVIDIA GeForce RTX 4090".to_owned(),
            gpu_vendor: GpuVendor::Nvidia,
            vram_bytes: 24 * 1024 * 1024 * 1024,
            ram_bytes: 64 * 1024 * 1024 * 1024,
            monitor_width: 3840,
            monitor_height: 2160,
            monitor_hz: 144,
            dlss_present: true,
            fsr_present: true,
            ..HardwareProbe::default()
        };
        apply_preset(HardwarePreset::AutoRecommended, &hw_24gb_nv, &mut cfg, &mut gfx);
        assert_eq!(cfg.console, ConsoleProfile::SeriesX);
        assert_eq!(gfx.resolution, "3840x2160");
        assert_eq!(gfx.upscaler, "dlss");
        assert_eq!(gfx.upscaler_mode, "quality");
        assert_eq!(gfx.texture_detail, "full");
        assert_eq!(gfx.keep_graphics_pipelines, "off");
        assert_eq!(cfg.frame_rate_cap, "144");

        apply_preset(HardwarePreset::LowLatency, &hw_24gb_nv, &mut cfg, &mut gfx);
        assert_eq!(gfx.reflex, "boost");
        assert_eq!(gfx.frame_generation, "off");
        assert_eq!(gfx.upscaler_mode, "performance");
        assert_eq!(cfg.frame_rate_cap, "144");
        // Its textures are its own, not those of the preset chosen before.
        assert_eq!(gfx.texture_detail, "full");
        apply_preset(HardwarePreset::LowLatency, &hw_8gb_amd, &mut cfg, &mut gfx);
        assert_eq!(gfx.texture_detail, "1 level down");
    }

    #[test]
    fn performance_selects_series_s_with_boost_controls_and_no_low_effect_overrides() {
        let mut hw = nvidia("NVIDIA GeForce RTX 4080", 16, true);
        hw.monitor_hz = 59;
        let mut cfg = LauncherConfig::default();
        let mut gfx = GraphicsSettings::default();
        let mut ini = SettingsIniFile::parse("[untested]\nwater_quality = high\n");
        apply_preset(HardwarePreset::LowLatency, &hw, &mut cfg, &mut gfx);
        let boost = gfx.clone();
        assert_eq!(cfg.console, ConsoleProfile::SeriesX);
        apply_preset(HardwarePreset::Performance, &hw, &mut cfg, &mut gfx);
        assert_eq!(cfg.console, ConsoleProfile::SeriesS);
        assert_eq!(gfx, boost);
        assert_eq!(gfx.resolution, "2560x1440");
        assert_eq!(cfg.frame_rate_cap, "144");
        assert_eq!((&*gfx.upscaler, &*gfx.upscaler_mode, &*gfx.reflex), ("dlss", "performance", "boost"));
        assert_eq!((&*gfx.frame_generation, &*gfx.rt_local_shadows), ("off", "default"));
        assert!(!cfg.engine_lowest);
        gfx.apply_to_ini(&mut ini);
        assert_eq!(ini.get("water_quality").as_deref(), Some("high"));
        assert!(ini.get("particle_quality").is_none());
        apply_preset(HardwarePreset::MaxFps, &hw, &mut cfg, &mut gfx);
        gfx.apply_to_ini(&mut ini);
        ini.set("particle_quality", "high", IniSection::Untested);
        apply_preset(HardwarePreset::Performance, &hw, &mut cfg, &mut gfx);
        gfx.apply_to_ini(&mut ini);
        assert_eq!(ini.get("particle_quality").as_deref(), Some("high"));
        assert_eq!(ini.get("water_quality").as_deref(), Some("default"));
        assert!(!cfg.engine_lowest);
    }

    #[test]
    fn quick_presets_leave_old_ids_readable_and_distinct() {
        for (id, preset) in [
            ("low-latency", HardwarePreset::LowLatency),
            ("max-fps", HardwarePreset::MaxFps),
            ("vram8-gb-safe-series-s", HardwarePreset::Vram8GbSafeSeriesS),
        ] {
            assert_eq!(serde_json::from_value::<HardwarePreset>(serde_json::json!(id)).unwrap(), preset);
            assert!(!HardwarePreset::QUICK.contains(&preset));
        }
        assert_eq!(serde_json::to_value(HardwarePreset::Performance).unwrap(), "performance");
    }

    /// `Legend Max FPS` sets the engine's levels to `low` and the next preset gives back only
    /// what it set. Levels the player chose without it are never touched.
    #[test]
    fn max_fps_lowers_the_engine_levels_and_the_next_preset_gives_them_back() {
        for hw in [nvidia("NVIDIA GeForce RTX 4080", 16, true), nvidia("NVIDIA GeForce RTX 3060 Ti", 8, true)] {
            let mut cfg = LauncherConfig::default();
            let mut gfx = GraphicsSettings::default();
            let mut ini = SettingsIniFile::parse("[untested]\nreflection_quality = low\ntree_quality = high\n");
            apply_preset(HardwarePreset::AutoRecommended, &hw, &mut cfg, &mut gfx);
            gfx.apply_to_ini(&mut ini);
            assert_eq!(ini.get("reflection_quality").as_deref(), Some("low"));
            assert!(ini.get("water_quality").is_none());

            apply_preset(HardwarePreset::MaxFps, &hw, &mut cfg, &mut gfx);
            assert_eq!(sanitize_for_stability(&hw, &mut cfg, &mut gfx), Vec::<String>::new());
            gfx.apply_to_ini(&mut ini);
            assert_eq!(cfg.console, ConsoleProfile::SeriesS);
            assert_eq!((gfx.upscaler_mode.as_str(), gfx.reflex.as_str()), ("performance", "boost"));
            for key in ENGINE_LOWEST_KEYS.iter().chain(&["rt_local_shadows"]) {
                assert_eq!(ini.get(key).as_deref(), Some("low"), "{key}");
                let setting = larp_game::settings::SETTINGS.iter().find(|s| s.key == *key).expect(key);
                assert!(setting.choices.iter().any(|c| c.text == "low" && c.value == 0.0), "{key}");
            }
            // At `low` the indirect light flickers near lamps: it keeps the console's level.
            assert!(ini.get("global_illumination_quality").is_none());
            assert!(!audit_settings_ini(&ini, &hw).needs_attention());
            assert_eq!(audit_settings_ini(&ini, &hw).untested_overrides, ["tree_quality"]);

            // A level raised in the game's menu since then is the player's.
            ini.set("water_quality", "high", IniSection::Untested);
            apply_preset(HardwarePreset::LowLatency, &hw, &mut cfg, &mut gfx);
            gfx.apply_to_ini(&mut ini);
            for key in ENGINE_LOWEST_KEYS.iter().filter(|k| **k != "water_quality") {
                assert_eq!(ini.get(key).as_deref(), Some("default"), "{key}");
            }
            assert_eq!(ini.get("rt_local_shadows").as_deref(), Some("default"));
            assert_eq!(ini.get("water_quality").as_deref(), Some("high"));
            assert_eq!(ini.get("tree_quality").as_deref(), Some("high"));
            assert!(!cfg.engine_lowest);
        }
    }

    #[test]
    fn stability_sanitizer_repairs_dangerous_or_mismatched_settings() {
        let hw_8gb_amd = HardwareProbe {
            gpu_name: "AMD Radeon RX 6600".to_owned(),
            gpu_vendor: GpuVendor::Amd,
            vram_bytes: 8 * 1024 * 1024 * 1024,
            ram_bytes: 16 * 1024 * 1024 * 1024,
            monitor_width: 1920,
            monitor_height: 1080,
            monitor_hz: 60,
            dlss_present: false,
            dlss_fg_present: false,
            fsr_present: true,
            ..HardwareProbe::default()
        };
        let mut cfg = LauncherConfig {
            console: ConsoleProfile::SeriesX,
            card_budget: CardBudget::FixedMb(16384),
            card_times_diag: true,
            ..LauncherConfig::default()
        };
        let mut gfx = GraphicsSettings {
            resolution: "3840x2160".to_owned(),
            upscaler: "dlss".to_owned(),
            upscaler_mode: "native".to_owned(),
            frame_generation: "6x".to_owned(),
            frame_generator: "ditto".to_owned(),
            reflex: "boost".to_owned(),
            texture_detail: "full".to_owned(),
            keep_graphics_pipelines: "on".to_owned(),
            ..GraphicsSettings::default()
        };

        let fixes = sanitize_for_stability(&hw_8gb_amd, &mut cfg, &mut gfx);
        assert!(!fixes.is_empty());
        assert_eq!(cfg.console, ConsoleProfile::SeriesS);
        assert_eq!(cfg.card_budget, CardBudget::Auto);
        assert!(!cfg.card_times_diag);
        assert_eq!(gfx.resolution, "1920x1080");
        assert_eq!(gfx.upscaler, "fsr");
        assert_eq!(gfx.upscaler_mode, "balanced");
        assert_eq!(gfx.frame_generation, "2x");
        assert_eq!(gfx.frame_generator, "default");
        assert_eq!(gfx.reflex, "default");
        assert_eq!(gfx.texture_detail, "1 level down");
        assert_eq!(gfx.keep_graphics_pipelines, "off");
    }

    fn nvidia(name: &str, vram_gib: u64, dlss_fg_present: bool) -> HardwareProbe {
        HardwareProbe {
            gpu_name: name.to_owned(),
            gpu_vendor: GpuVendor::Nvidia,
            vram_bytes: vram_gib * 1024 * 1024 * 1024,
            ram_bytes: 32 * 1024 * 1024 * 1024,
            monitor_width: 2560,
            monitor_height: 1440,
            monitor_hz: 240,
            dlss_present: true,
            dlss_fg_present,
            fsr_present: true,
            ..HardwareProbe::default()
        }
    }

    #[test]
    fn mfg_3x_4x_unlocks_only_on_rtx50_with_dlss_fg_and_more_than_8gb() {
        let rtx5090 = nvidia("NVIDIA GeForce RTX 5090", 32, true);
        let rtx5070 = nvidia("NVIDIA GeForce RTX 5070", 12, true);
        let rtx5060_8gb = nvidia("NVIDIA GeForce RTX 5060", 8, true);
        let rtx4090 = nvidia("NVIDIA GeForce RTX 4090", 24, true);
        let rtx4080 = nvidia("NVIDIA GeForce RTX 4080", 16, true);
        let rtx5090_no_dlssg = nvidia("NVIDIA GeForce RTX 5090", 32, false);

        assert_eq!(max_frame_generation(&rtx5090, "default"), 4);
        assert_eq!(max_frame_generation(&rtx5090, "dlss"), 4);
        assert_eq!(max_frame_generation(&rtx5070, "dlss"), 4);
        assert_eq!(max_frame_generation(&rtx5090, "fsr"), 2, "FSR FG makes one frame");
        assert_eq!(max_frame_generation(&rtx5090, "mvfg"), 2);
        assert_eq!(max_frame_generation(&rtx5060_8gb, "dlss"), 2, "<= 8 GB VRAM keeps 2x");
        assert_eq!(max_frame_generation(&rtx4090, "dlss"), 2, "RTX 40 stays at 2x");
        assert_eq!(max_frame_generation(&rtx4080, "default"), 2);
        assert_eq!(max_frame_generation(&rtx5090_no_dlssg, "default"), 2, "no nvngx_dlssg.dll");

        let shown = |hw: &HardwareProbe, generator: &str| -> Vec<&str> {
            safe_frame_generation_choices(hw, generator).into_iter().map(|(v, _)| v).collect()
        };
        assert_eq!(shown(&rtx5090, "dlss"), ["default", "off", "2x", "3x", "4x"]);
        assert_eq!(shown(&rtx4080, "dlss"), ["default", "off", "2x"]);
        assert_eq!(shown(&rtx5090, "fsr"), ["default", "off", "2x"]);

        // The Stability Guard keeps 3x/4x on RTX 50 and never lets them fall back silently ...
        let guarded = |hw: &HardwareProbe, fg: &str, generator: &str| {
            let mut cfg = LauncherConfig::default();
            let mut gfx = GraphicsSettings {
                frame_generation: fg.to_owned(),
                frame_generator: generator.to_owned(),
                upscaler: "dlss".to_owned(),
                ..GraphicsSettings::default()
            };
            let _ = sanitize_for_stability(hw, &mut cfg, &mut gfx);
            gfx.frame_generation
        };
        assert_eq!(guarded(&rtx5090, "3x", "dlss"), "3x");
        assert_eq!(guarded(&rtx5090, "4x", "default"), "4x");
        assert_eq!(guarded(&rtx5090, "6x", "dlss"), "4x", "clamped to the unlocked maximum");
        // ... and clamps them to 2x on RTX 40, on 8 GB and for one-frame backends.
        assert_eq!(guarded(&rtx4090, "3x", "dlss"), "2x");
        assert_eq!(guarded(&rtx4080, "4x", "default"), "2x");
        assert_eq!(guarded(&rtx5060_8gb, "4x", "dlss"), "2x");
        assert_eq!(guarded(&rtx5090, "4x", "fsr"), "2x");
        assert_eq!(guarded(&rtx5090, "off", "dlss"), "off");
    }

    #[test]
    fn mfg_factor_reaches_the_runtime_settings_table_unchanged() {
        // `larp-hle` reads `frame_generation` with `larp-game`'s table and calls
        // `larp_gpu::dlssfg::ask(value)`: value = generated frames per rendered one,
        // which `slfg::switch` / `dlssfg` then cap by the card's native maximum.
        let setting = larp_game::settings::SETTINGS
            .iter()
            .find(|s| s.key == "frame_generation")
            .expect("runtime frame_generation setting");
        for (factor, generated) in [("2x", 1.0), ("3x", 2.0), ("4x", 3.0)] {
            let mut ini = SettingsIniFile::default();
            let gfx = GraphicsSettings {
                frame_generation: factor.to_owned(),
                frame_generator: "dlss".to_owned(),
                ..GraphicsSettings::default()
            };
            gfx.apply_to_ini(&mut ini);
            let written = ini.to_text();
            assert!(written.contains(&format!("frame_generation = {factor}\n")), "{written}");
            let reparsed = SettingsIniFile::parse(&written);
            assert_eq!(GraphicsSettings::from_ini(&reparsed).frame_generation, factor);
            let choice = setting
                .choices
                .iter()
                .find(|c| c.text == factor)
                .unwrap_or_else(|| panic!("runtime must accept {factor}"));
            assert_eq!(choice.value, generated, "{factor}");
        }
        for (value, _) in FRAME_GEN_CHOICES.iter().filter(|(v, _)| *v != "default") {
            assert!(setting.choices.iter().any(|c| c.text == *value), "{value} is not a runtime value");
        }
        // A runtime-only factor is read as written so the guard can clamp it.
        let ini = SettingsIniFile::parse("[picture]\nframe_generation = 6X\n");
        assert_eq!(GraphicsSettings::from_ini(&ini).frame_generation, "6x");
        let ini = SettingsIniFile::parse("[picture]\nframe_generation = turbo\n");
        assert_eq!(GraphicsSettings::from_ini(&ini).frame_generation, "default");
    }

    fn with_monitor(mut hw: HardwareProbe, w: u32, h: u32) -> HardwareProbe {
        hw.monitor_width = w;
        hw.monitor_height = h;
        hw
    }

    #[test]
    fn ultrawide_switch_matches_the_monitor_and_the_vram_tier() {
        // Monitor detection: aspect >= 2.2 is ultrawide, mapped to the closest native mode.
        assert!(!monitor_is_ultrawide(2560, 1440));
        assert!(!monitor_is_ultrawide(0, 0));
        assert!(monitor_is_ultrawide(2560, 1080));
        assert_eq!(monitor_aspect_label(3440, 1440), "21:9");
        assert_eq!(monitor_aspect_label(3840, 1200), "32:10");
        assert_eq!(monitor_aspect_label(5120, 1440), "32:9");
        assert_eq!(monitor_aspect_label(1920, 1080), "16:9");
        assert_eq!(ultrawide_resolution_for_monitor(3440, 1440), "3440x1440");
        assert_eq!(ultrawide_resolution_for_monitor(2560, 1080), "3440x1440");
        assert_eq!(ultrawide_resolution_for_monitor(3840, 1600), "3440x1440");
        assert_eq!(ultrawide_resolution_for_monitor(3840, 1200), "3840x1200");
        assert_eq!(ultrawide_resolution_for_monitor(5120, 1440), "5120x1440");
        assert_eq!(ultrawide_resolution_for_monitor(3840, 1080), "5120x1440");
        assert_eq!(ultrawide_resolution_for_monitor(1920, 1080), "3440x1440");

        // VRAM tier: the same >= 14 GB tier that lists the ultrawide sizes at all.
        let rtx4080 = with_monitor(nvidia("NVIDIA GeForce RTX 4080", 16, true), 5120, 1440);
        let rtx4070 = with_monitor(nvidia("NVIDIA GeForce RTX 4070", 12, true), 3440, 1440);
        let rtx4060 = with_monitor(nvidia("NVIDIA GeForce RTX 4060", 8, true), 3440, 1440);
        assert!(ultrawide_allowed(&rtx4080));
        assert!(!ultrawide_allowed(&rtx4070));
        assert!(!ultrawide_allowed(&rtx4060));
        for hw in [&rtx4080, &rtx4070, &rtx4060] {
            let listed = safe_resolution_choices(hw, false)
                .iter()
                .any(|(v, _)| ULTRAWIDE_RESOLUTIONS.contains(v));
            assert_eq!(listed, ultrawide_allowed(hw), "{}", hw.gpu_name);
        }

        // Switching on picks the monitor's mode; switching off never stays ultrawide.
        assert_eq!(ultrawide_switch_resolution(&rtx4080, true), "5120x1440");
        let off = ultrawide_switch_resolution(&rtx4080, false);
        assert!(!is_ultrawide_resolution(off), "{off}");
        let rtx4090_uw = with_monitor(nvidia("NVIDIA GeForce RTX 4090", 24, true), 3440, 1440);
        assert_eq!(recommended_resolution_for_hardware(&rtx4090_uw), "3440x1440");
        assert_eq!(ultrawide_switch_resolution(&rtx4090_uw, false), "2560x1440");
        assert_eq!(ultrawide_switch_resolution(&rtx4090_uw, true), "3440x1440");

        // The guard keeps a chosen ultrawide size on a GPU that may use it.
        let mut cfg = LauncherConfig::default();
        let mut gfx = GraphicsSettings {
            resolution: ultrawide_switch_resolution(&rtx4080, true).to_owned(),
            ..GraphicsSettings::default()
        };
        let fixes = sanitize_for_stability(&rtx4080, &mut cfg, &mut gfx);
        assert_eq!(gfx.resolution, "5120x1440", "{fixes:?}");
        // ...and clamps it below 10 GiB VRAM.
        let mut gfx = GraphicsSettings { resolution: "3440x1440".to_owned(), ..GraphicsSettings::default() };
        let _ = sanitize_for_stability(&rtx4060, &mut cfg, &mut gfx);
        assert_eq!(gfx.resolution, "1920x1080");
    }

    #[test]
    fn player_overrides_only_apply_to_a_known_small_series_s_output() {
        let hw = HardwareProbe { vram_bytes: 8 << 30, ..HardwareProbe::default() };
        for (res, console, keep) in [
            ("1920x1080", ConsoleProfile::SeriesS, true),
            ("1920x1080", ConsoleProfile::SeriesX, false),
            ("default", ConsoleProfile::SeriesS, false),
            ("2560x1440", ConsoleProfile::SeriesS, false),
            ("18446744073709551615x2", ConsoleProfile::SeriesS, false),
        ] {
            let mut cfg = LauncherConfig { console, ..LauncherConfig::default() };
            let mut gfx = GraphicsSettings {
                resolution: res.to_owned(), texture_detail: "full".to_owned(), upscaler_mode: "native".to_owned(),
                ..GraphicsSettings::default()
            };
            guard_player_settings(&hw, &mut cfg, &mut gfx);
            assert_eq!(cfg.console, ConsoleProfile::SeriesS);
            assert_eq!(gfx.texture_detail == "full", keep);
            assert_eq!(gfx.upscaler_mode == "native", keep);
            sanitize_for_stability(&hw, &mut cfg, &mut gfx);
            assert_eq!(gfx.texture_detail, "1 level down");
            assert_ne!(gfx.upscaler_mode, "native");
        }
    }

    #[test]
    fn unlock_1440p_on_8gb_is_opt_in_and_forces_performance_upscaling() {
        let rtx4060 = nvidia("NVIDIA GeForce RTX 4060", 8, true);
        let unlocked = LauncherConfig { unlock_1440p_low_vram: true, ..LauncherConfig::default() };

        // Default off: 1080p ceiling, 1440p clamped exactly as before.
        assert!(!LauncherConfig::default().unlock_1440p_low_vram);
        assert!(!safe_resolution_choices(&rtx4060, false).iter().any(|(v, _)| *v == "2560x1440"));
        let mut cfg = LauncherConfig::default();
        let mut gfx = GraphicsSettings { resolution: "2560x1440".to_owned(), ..GraphicsSettings::default() };
        let _ = sanitize_for_stability(&rtx4060, &mut cfg, &mut gfx);
        assert_eq!(gfx.resolution, "1920x1080");

        // Opted in: 1440p listed (nothing larger), kept, with Performance DLSS and FG off.
        let res = safe_resolution_choices(&rtx4060, true);
        assert!(res.iter().any(|(v, _)| *v == "2560x1440"));
        assert!(!res.iter().any(|(v, _)| ULTRAWIDE_RESOLUTIONS.contains(v) || *v == "3840x2160"));
        let mut cfg = unlocked.clone();
        let mut gfx = GraphicsSettings {
            resolution: "2560x1440".to_owned(),
            upscaler: "off".to_owned(),
            upscaler_mode: "quality".to_owned(),
            frame_generation: "2x".to_owned(),
            ..GraphicsSettings::default()
        };
        let fixes = sanitize_for_stability(&rtx4060, &mut cfg, &mut gfx);
        assert_eq!(gfx.resolution, "2560x1440", "{fixes:?}");
        assert_eq!(gfx.upscaler, "dlss");
        assert_eq!(gfx.upscaler_mode, "performance");
        assert_eq!(gfx.frame_generation, "off");
        assert_eq!(cfg.console, ConsoleProfile::SeriesS, "Series S stays locked");
        assert_eq!(gfx.texture_detail, "1 level down");
        // Default is Quality, so only the two explicit low modes can pass through unchanged.
        for (mode, expected) in [
            ("ultra performance", "ultra performance"),
            ("performance", "performance"),
            ("default", "performance"),
        ] {
            let mut gfx = GraphicsSettings {
                resolution: "2560x1440".to_owned(),
                upscaler_mode: mode.to_owned(),
                ..GraphicsSettings::default()
            };
            let _ = sanitize_for_stability(&rtx4060, &mut unlocked.clone(), &mut gfx);
            assert_eq!(gfx.upscaler_mode, expected);
            assert_eq!(gfx.resolution, "2560x1440");
        }
        // Larger than 1440p is still clamped, even when opted in.
        let mut gfx = GraphicsSettings { resolution: "3440x1440".to_owned(), ..GraphicsSettings::default() };
        let _ = sanitize_for_stability(&rtx4060, &mut unlocked.clone(), &mut gfx);
        assert_eq!(gfx.resolution, "1920x1080");

        // AMD 8 GB with FSR: FSR is switched on.
        let rx7600 = HardwareProbe {
            gpu_name: "AMD Radeon RX 7600".to_owned(),
            gpu_vendor: GpuVendor::Amd,
            vram_bytes: 8 * 1024 * 1024 * 1024,
            fsr_present: true,
            ..HardwareProbe::default()
        };
        let mut gfx = GraphicsSettings {
            resolution: "2560x1440".to_owned(),
            upscaler: "off".to_owned(),
            ..GraphicsSettings::default()
        };
        let _ = sanitize_for_stability(&rx7600, &mut unlocked.clone(), &mut gfx);
        assert_eq!((gfx.resolution.as_str(), gfx.upscaler.as_str()), ("2560x1440", "fsr"));

        // No DLSS / FSR installed: the override cannot apply, 1080p stays.
        let bare = HardwareProbe { fsr_present: false, ..rx7600 };
        assert!(!low_vram_1440p_possible(&bare));
        assert!(low_vram_1440p_possible(&rtx4060));
        let mut gfx = GraphicsSettings { resolution: "2560x1440".to_owned(), ..GraphicsSettings::default() };
        let fixes = sanitize_for_stability(&bare, &mut unlocked.clone(), &mut gfx);
        assert_eq!(gfx.resolution, "1920x1080", "{fixes:?}");

        // > 8 GB GPUs are unaffected by the flag; the safe presets switch it off.
        assert!(!low_vram_1440p_possible(&nvidia("NVIDIA GeForce RTX 4070", 12, true)));
        let mut cfg = unlocked.clone();
        let mut gfx = GraphicsSettings::default();
        apply_preset(HardwarePreset::AutoRecommended, &rtx4060, &mut cfg, &mut gfx);
        assert!(!cfg.unlock_1440p_low_vram);
        assert_eq!(gfx.resolution, "1920x1080");
    }

    #[test]
    fn unlock_1440p_is_for_the_8gb_class_only_6gb_stays_at_1080p() {
        let gib = |g: f64| (g * f64::from(1u32 << 30)) as u64;
        let card = |name: &str, vram: u64| HardwareProbe { vram_bytes: vram, ..nvidia(name, 0, true) };
        let rtx2060_6gb = card("NVIDIA GeForce RTX 2060", gib(6.0));
        let rtx3050_6gb = card("NVIDIA GeForce RTX 3050 6GB Laptop GPU", gib(5.8));
        let just_under = card("NVIDIA GeForce test", gib(7.49));
        let rtx4060_8gb = card("NVIDIA GeForce RTX 4060", gib(7.996)); // as an 8 GB card reports it
        let rtx3070_8gb = card("NVIDIA GeForce RTX 3070", gib(8.0));
        let unlocked = LauncherConfig { unlock_1440p_low_vram: true, ..LauncherConfig::default() };

        for hw in [&rtx2060_6gb, &rtx3050_6gb, &just_under] {
            assert!(hw.is_low_vram_gpu());
            assert!(!low_vram_1440p_class(hw) && !low_vram_1440p_possible(hw), "{}", hw.gpu_name);
            assert!(!safe_resolution_choices(hw, true).iter().any(|(v, _)| *v == "2560x1440"), "{}", hw.gpu_name);
            let mut gfx = GraphicsSettings { resolution: "2560x1440".to_owned(), ..GraphicsSettings::default() };
            let _ = sanitize_for_stability(hw, &mut unlocked.clone(), &mut gfx);
            assert_eq!(gfx.resolution, "1920x1080", "{} must stay at 1080p even when unlocked", hw.gpu_name);
        }
        for hw in [&rtx4060_8gb, &rtx3070_8gb] {
            assert!(low_vram_1440p_class(hw) && low_vram_1440p_possible(hw), "{}", hw.gpu_name);
            assert!(safe_resolution_choices(hw, true).iter().any(|(v, _)| *v == "2560x1440"), "{}", hw.gpu_name);
            assert!(!safe_resolution_choices(hw, false).iter().any(|(v, _)| *v == "2560x1440"));
            let mut gfx = GraphicsSettings { resolution: "2560x1440".to_owned(), ..GraphicsSettings::default() };
            let _ = sanitize_for_stability(hw, &mut unlocked.clone(), &mut gfx);
            assert_eq!(gfx.resolution, "2560x1440", "{}", hw.gpu_name);
        }
        // 10 GB and up is not a low-VRAM card: the override does not apply there.
        assert!(!low_vram_1440p_class(&card("NVIDIA GeForce RTX 3080", gib(10.0))));
    }

    #[test]
    fn ultrawide_resolution_reaches_the_runtime_native_ultrawide_path() {
        // `apps/larp` reads `resolution` with `larp-game`'s table and turns on
        // native ultrawide output (`uses_native_ultrawide`) for exactly these sizes.
        let setting = larp_game::settings::SETTINGS
            .iter()
            .find(|s| s.key == "resolution")
            .expect("runtime resolution setting");
        assert_eq!(setting.env, Some("LARP_RESOLUTION"));
        for res in ULTRAWIDE_RESOLUTIONS {
            let mut ini = SettingsIniFile::default();
            let gfx = GraphicsSettings { resolution: res.to_owned(), ..GraphicsSettings::default() };
            gfx.apply_to_ini(&mut ini);
            let written = ini.to_text();
            assert!(written.contains(&format!("resolution = {res}\n")), "{written}");
            let reparsed = GraphicsSettings::from_ini(&SettingsIniFile::parse(&written));
            assert_eq!(reparsed.resolution, res);
            assert!(!reparsed.use_custom_resolution, "{res} must stay a preset");
            let choice = setting
                .choices
                .iter()
                .find(|c| c.text == res)
                .unwrap_or_else(|| panic!("runtime must accept {res}"));
            let (w, h) = larp_game::settings::size_of(choice.value);
            assert_eq!(format!("{w}x{h}"), res);
            assert!(RESOLUTION_CHOICES.iter().any(|(v, _)| *v == res));
        }
        assert!(!is_ultrawide_resolution("3840x2160"));
        assert!(!is_ultrawide_resolution("2560x1440"));
        assert!(is_ultrawide_resolution(" 3440X1440 "));
    }

    #[test]
    fn recommended_fps_cap_tracks_monitor_refresh_rate() {
        assert_eq!(recommended_fps_cap_for_monitor(0), "60");
        assert_eq!(recommended_fps_cap_for_monitor(60), "60");
        assert_eq!(recommended_fps_cap_for_monitor(75), "90");
        assert_eq!(recommended_fps_cap_for_monitor(120), "120");
        assert_eq!(recommended_fps_cap_for_monitor(144), "144");
        assert_eq!(recommended_fps_cap_for_monitor(165), "165");
        assert_eq!(recommended_fps_cap_for_monitor(240), "240");
    }

    #[test]
    fn atomic_save_and_reload_round_trips_settings_ini_on_disk() {
        let dir = std::env::temp_dir().join(format!("legend-ini-save-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let path = dir.join("settings.ini");

        let mut ini = SettingsIniFile::load_or_default(&path).unwrap();
        let mut gfx = GraphicsSettings::from_ini(&ini);
        gfx.resolution = "2560x1440".to_owned();
        gfx.upscaler = "dlss".to_owned();
        gfx.upscaler_mode = "quality".to_owned();
        gfx.frame_generation = "2x".to_owned();
        gfx.frame_generator = "dlss".to_owned();
        gfx.exposure = "+0.25".to_owned();
        gfx.hud_scale = "75%".to_owned();
        gfx.hud_placement = "screen edges".to_owned();
        gfx.audio_buffer = "high".to_owned();
        gfx.audio_reverb = "off".to_owned();
        gfx.apply_to_ini(&mut ini);
        ini.save(&path).unwrap();

        let reloaded = SettingsIniFile::load_or_default(&path).unwrap();
        let gfx2 = GraphicsSettings::from_ini(&reloaded);
        assert_eq!(gfx2, gfx);
        assert_eq!(reloaded.get("audio_buffer").as_deref(), Some("high"));
        assert_eq!(reloaded.get("audio_reverb").as_deref(), Some("off"));

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn low_vram_risky_untested_keys_all_exist_on_untested_page() {
        for &key in LOW_VRAM_RISKY_UNTESTED_KEYS {
            let setting = larp_game::settings::SETTINGS
                .iter()
                .find(|s| s.key == key)
                .unwrap_or_else(|| panic!("risky key `{key}` missing from larp_game::settings::SETTINGS"));
            assert_eq!(
                setting.page,
                larp_game::settings::Page::Untested,
                "risky key `{key}` must be on Page::Untested"
            );
        }
        // Every key in the default template must pass the audit cleanly on any GPU.
        let clean = SettingsIniFile::default();
        assert!(!audit_settings_ini(&clean, &nvidia("NVIDIA GeForce RTX 5060", 8, true)).needs_attention());
        assert!(!audit_settings_ini(&clean, &nvidia("NVIDIA GeForce RTX 4080", 16, true)).needs_attention());
    }

    #[test]
    fn audit_flags_foreign_keys_and_low_vram_untested_overrides_without_false_positives() {
        let gpu_8gb = nvidia("NVIDIA GeForce RTX 5060", 8, true);
        let gpu_16gb = nvidia("NVIDIA GeForce RTX 4080", 16, true);

        // 1. Clean Legend settings + one harmless [untested] tweak on 16 GB -> no warning.
        let mild = SettingsIniFile::parse(
            "[picture]\nupscaler = dlss\nupscaler_mode = quality\ncolor_lut = 04-Forest-45\ncolor_lut_strength = 60\n\
             [untested]\ngrass_lod = 1\nwater_quality = default\n[layer]\naudio_buffer = high\n",
        );
        let mild_16 = audit_settings_ini(&mild, &gpu_16gb);
        assert!(!mild_16.needs_attention(), "{mild_16:?}");
        assert_eq!(mild_16.untested_overrides, vec!["grass_lod"]);
        // On 8 GB, grass_lod alone is also not in the risky texture/VRAM set and < 10 overrides.
        assert!(!audit_settings_ini(&mild, &gpu_8gb).needs_attention());

        // 2. Legacy renamed larp key must NOT be flagged as an unknown foreign key.
        let renamed = SettingsIniFile::parse("[untested]\ntex_lod_scale_lod = default\n");
        let renamed_audit = audit_settings_ini(&renamed, &gpu_8gb);
        assert!(renamed_audit.unknown_keys.is_empty());
        assert!(!renamed_audit.needs_attention());

        // 3. Risky 8 GB texture/VRAM override (e.g. people_texture_limit = ultra) flags on 8 GB, not 16 GB.
        let vram_risk = SettingsIniFile::parse(
            "[picture]\nupscaler = dlss\n[untested]\npeople_texture_limit = ultra\ntexture_level_bias = 0\n",
        );
        let risk_8 = audit_settings_ini(&vram_risk, &gpu_8gb);
        assert!(risk_8.needs_attention());
        assert_eq!(risk_8.low_vram_risky_overrides, vec!["people_texture_limit", "texture_level_bias"]);
        assert!(!audit_settings_ini(&vram_risk, &gpu_16gb).needs_attention());

        // 4. Hogalla-style foreign settings.ini with unknown keys + bulk [untested] overrides flags on ALL GPUs.
        let foreign = SettingsIniFile::parse(
            "[picture]\nupscaler = dlss\nupscaler_mode = quality\n\
             upscaler_sharpener = 1\nray_reconstruction = on\ndisplay_mode = borderless\n\
             depth_of_field = off\nvignette = off\naim_vignette = off\ndraw_scale = 1\n\
             crowd_density = 1\ntraffic_density = 1\nfilm_grain = off\nweather_fix = on\n\
             [untested]\npeople_texture_limit = ultra\ndeepsurface_quality = ultra\ntexture_level_bias = 0\n",
        );
        let f8 = audit_settings_ini(&foreign, &gpu_8gb);
        assert!(f8.needs_attention());
        assert_eq!(f8.unknown_keys.len(), 11);
        assert_eq!(f8.low_vram_risky_overrides.len(), 3);
        let f16 = audit_settings_ini(&foreign, &gpu_16gb);
        assert!(f16.needs_attention());
        assert_eq!(f16.unknown_keys.len(), 11);
        assert!(f16.low_vram_risky_overrides.is_empty());

        // 5. Last occurrence wins: resetting an untested override back to `default` clears it.
        let overridden_back = SettingsIniFile::parse(
            "[untested]\npeople_texture_limit = ultra\npeople_texture_limit = default\n",
        );
        assert!(!audit_settings_ini(&overridden_back, &gpu_8gb).needs_attention());
    }

    #[test]
    fn only_qualified_cards_offer_x_pro_and_an_unknown_card_offers_no_presets() {
        for gb in [0, 6, 8, 9, 10, 12, 14, 15, 16, 24] {
            let hw = nvidia("test adapter", gb, true);
            let auto = default_preset_for_hardware(&hw);
            assert_eq!(HardwarePreset::HighQualitySeriesX1440p.available(&hw), gb >= 15);
            assert_eq!(HardwarePreset::Vram8GbSafeSeriesS.available(&hw), gb >= 8);
            if gb == 0 {
                assert!(HardwarePreset::ALL.iter().all(|p| !p.available(&hw)));
            } else {
                assert!(auto.available(&hw));
                assert_eq!(auto.console(&hw) == ConsoleProfile::SeriesS, gb < 10);
            }
        }
    }

    #[test]
    fn u07_first_run_preset_and_legend_reference_rt_local_shadows() {
        let gpu_8gb = nvidia("NVIDIA GeForce RTX 4060", 8, true);
        let gpu_16gb = nvidia("NVIDIA GeForce RTX 4080", 16, true);
        let gpu_24gb = HardwareProbe {
            monitor_width: 3840,
            monitor_height: 2160,
            ..nvidia("NVIDIA GeForce RTX 4090", 24, true)
        };

        // First-run auto-selection: >= 20 GB -> Legend Series X Pro; <= 16 GB -> AutoRecommended.
        assert_eq!(default_preset_for_hardware(&gpu_8gb), HardwarePreset::AutoRecommended);
        assert_eq!(default_preset_for_hardware(&gpu_16gb), HardwarePreset::AutoRecommended);
        assert_eq!(
            default_preset_for_hardware(&gpu_24gb),
            HardwarePreset::HighQualitySeriesX1440p
        );

        // Legend Series X Pro enables rt_local_shadows = high on >= 16 GB, never on 8 GB,
        // and does not trigger a false settings.ini audit warning.
        let mut cfg = LauncherConfig::default();
        let mut gfx = GraphicsSettings::default();
        let mut ini = SettingsIniFile::default();

        apply_preset(HardwarePreset::HighQualitySeriesX1440p, &gpu_16gb, &mut cfg, &mut gfx);
        assert_eq!(gfx.rt_local_shadows, "high");
        gfx.apply_to_ini(&mut ini);
        assert_eq!(ini.get("rt_local_shadows").as_deref(), Some("high"));
        assert!(!audit_settings_ini(&ini, &gpu_16gb).needs_attention());

        // Switching to AutoRecommended resets an existing rt_local_shadows back to default.
        apply_preset(HardwarePreset::AutoRecommended, &gpu_16gb, &mut cfg, &mut gfx);
        assert_eq!(gfx.rt_local_shadows, "default");
        gfx.apply_to_ini(&mut ini);
        assert_eq!(ini.get("rt_local_shadows").as_deref(), Some("default"));

        // Fresh default INI without rt_local_shadows stays clean (no [untested] emitted).
        let mut clean_ini = SettingsIniFile::default();
        gfx.apply_to_ini(&mut clean_ini);
        assert!(clean_ini.get("rt_local_shadows").is_none());

        // Stability Guard resets rt_local_shadows = high back to default on <= 8 GB GPUs.
        gfx.rt_local_shadows = "high".to_owned();
        let fixes = sanitize_for_stability(&gpu_8gb, &mut cfg, &mut gfx);
        assert_eq!(gfx.rt_local_shadows, "default");
        assert!(fixes.iter().any(|f| f.contains("RT local shadows")));
    }

    #[test]
    fn a_preset_takes_dlss_once_it_is_there_and_nothing_else_changes() {
        let with = nvidia("NVIDIA GeForce RTX 4080", 16, true);
        let without = HardwareProbe { dlss_present: false, ..with.clone() };
        let set = |preset, hw: &HardwareProbe| {
            let mut cfg = LauncherConfig { active_preset: Some(preset), ..LauncherConfig::default() };
            let mut gfx = GraphicsSettings::default();
            apply_preset(preset, hw, &mut cfg, &mut gfx);
            (cfg, gfx)
        };
        for preset in HardwarePreset::ALL {
            // As if the files had been there when it was set, and only once.
            let (mut cfg, mut gfx) = set(preset, &without);
            assert_eq!(gfx.upscaler, "fsr", "{preset:?}");
            assert!(!give_preset_dlss(&without, &mut cfg, &mut gfx));
            assert!(!preset_dlss_wait_over(&without, &cfg));
            assert!(give_preset_dlss(&with, &mut cfg, &mut gfx), "{preset:?}");
            let (_, meant) = set(preset, &with);
            assert_eq!((&gfx.upscaler, &gfx.upscaler_sharpening), (&meant.upscaler, &meant.upscaler_sharpening), "{preset:?}");
            assert_eq!(gfx.upscaler, "dlss");
            // The wait ends with the caller, once the files are saved.
            assert!(cfg.preset_waits_for_dlss && preset_dlss_wait_over(&with, &cfg));
            cfg.preset_waits_for_dlss = false;
            gfx.upscaler = "fsr".to_owned();
            assert!(!give_preset_dlss(&with, &mut cfg, &mut gfx), "FSR picked with DLSS there stays");

            // Picked in the game's own menu while the files were missing.
            let (mut cfg, mut gfx) = set(preset, &without);
            gfx.resolution = "1280x720".to_owned();
            gfx.motion_blur = "on".to_owned();
            gfx.upscaler_sharpening = "0.7".to_owned();
            let mut meant = gfx.clone();
            meant.upscaler = "dlss".to_owned();
            assert!(give_preset_dlss(&with, &mut cfg, &mut gfx));
            assert_eq!(gfx, meant, "{preset:?}");

            let (mut cfg, mut gfx) = set(preset, &without);
            gfx.upscaler = "off".to_owned();
            assert!(!give_preset_dlss(&with, &mut cfg, &mut gfx));
            assert_eq!(gfx.upscaler, "off", "{preset:?}");
            // Over all the same: what was picked stays.
            assert!(preset_dlss_wait_over(&with, &cfg));
        }

        // A file from before 0.4.1 does not say whether its preset waits: a look without the files does.
        let (mut cfg, mut gfx) = set(HardwarePreset::LowLatency, &without);
        cfg.preset_waits_for_dlss = false;
        assert!(!give_preset_dlss(&with, &mut cfg.clone(), &mut gfx.clone()));
        assert!(!give_preset_dlss(&without, &mut cfg, &mut gfx));
        assert!(give_preset_dlss(&with, &mut cfg, &mut gfx));

        // Settings of the player's own, and other cards.
        let (mut cfg, mut gfx) = set(HardwarePreset::LowLatency, &without);
        cfg.active_preset = None;
        assert!(!give_preset_dlss(&with, &mut cfg, &mut gfx));
        assert!(!preset_dlss_wait_over(&with, &cfg));
        let radeon = HardwareProbe { gpu_vendor: GpuVendor::Amd, ..without.clone() };
        let (mut cfg, mut gfx) = set(HardwarePreset::LowLatency, &radeon);
        assert!(!cfg.preset_waits_for_dlss && !give_preset_dlss(&radeon, &mut cfg, &mut gfx));
        assert!(!cfg.preset_waits_for_dlss);
    }

    #[test]
    fn a_save_over_a_file_changed_since_keeps_what_the_launcher_did_not_change() {
        let read = SettingsIniFile::parse(
            "; mine\nlanguage = en\n[picture]\nupscaler = fsr ; picked\nmotion_blur = off\nhud_scale = default\n[layer]\naudio_buffer = default\n",
        );
        let mut mine = read.clone();
        mine.set("upscaler", "dlss", IniSection::Picture);
        mine.set("hud_scale", "90", IniSection::Picture);
        mine.set("reflex", "on", IniSection::Picture);
        mine.set("audio_reverb", "high", IniSection::Layer);
        // The game's menu wrote the file since: another motion blur, the same HUD scale changed
        // too, a key of its own, and a comment.
        let disk = SettingsIniFile::parse(
            "; mine\nlanguage = de\n[picture]\nupscaler = fsr ; picked\nmotion_blur = on\nhud_scale = 110\n; game\nfov = 80\n[layer]\naudio_buffer = default\n",
        );
        let merged = mine.merged_into(&read, disk);
        let got = |key: &str| merged.get(key).unwrap_or_default();
        assert_eq!(got("motion_blur"), "on", "kept from the game");
        assert_eq!(got("language"), "de", "kept from the game");
        assert_eq!(got("fov"), "80", "kept from the game");
        assert_eq!(got("upscaler"), "dlss", "changed in the launcher");
        assert_eq!(got("hud_scale"), "90", "changed in both: the save is the newer pick");
        assert_eq!(got("reflex"), "on");
        assert_eq!(got("audio_reverb"), "high");
        let text = merged.to_text();
        assert!(text.contains("upscaler = dlss ; picked") && text.contains("; game"), "{text}");
        let layer = text.find("[layer]").unwrap();
        assert!(text.find("reflex = on").unwrap() < layer && text.find("audio_reverb = high").unwrap() > layer, "{text}");
        // Nothing changed in the launcher: the file stays as the game left it.
        let disk = SettingsIniFile::parse("[picture]\nmotion_blur = on\n");
        assert_eq!(read.merged_into(&read, disk.clone()), disk);
    }

    /// [`preset_keys`] are what a preset sets, whatever was there before, and a preset sets no
    /// other key: those stay the player's.
    #[test]
    fn preset_keys_are_what_a_preset_sets_and_nothing_else() {
        let picked = GraphicsSettings {
            language: "de".to_owned(),
            resolution: "2560x1440".to_owned(),
            upscaler: "off".to_owned(),
            upscaler_mode: "native".to_owned(),
            upscaler_sharpening: "0.9".to_owned(),
            hud_placement: "screen edges".to_owned(),
            hud_scale: "75%".to_owned(),
            exposure: "+1.0".to_owned(),
            frame_generation: "2x".to_owned(),
            frame_generator: "mvfg".to_owned(),
            reflex: "off".to_owned(),
            texture_detail: "2 levels down".to_owned(),
            first_person: "on".to_owned(),
            motion_blur: "on".to_owned(),
            pipeline_cache_dir: "pipelines".to_owned(),
            keep_graphics_pipelines: "on".to_owned(),
            audio_buffer: "high".to_owned(),
            audio_reverb: "off".to_owned(),
            rt_local_shadows: "ultra".to_owned(),
            ..GraphicsSettings::default()
        };
        let radeon_without_fsr = HardwareProbe {
            gpu_vendor: GpuVendor::Amd,
            dlss_present: false,
            fsr_present: false,
            ..nvidia("AMD Radeon RX 7900 XTX", 24, false)
        };
        let written = |gfx: &GraphicsSettings| {
            let mut ini = SettingsIniFile::parse("");
            gfx.apply_to_ini(&mut ini);
            ini
        };
        for hw in [nvidia("NVIDIA GeForce RTX 4080", 16, true), nvidia("NVIDIA GeForce RTX 3060 Ti", 8, false), radeon_without_fsr] {
            for preset in HardwarePreset::ALL {
                if !preset.available(&hw) {
                    let mut cfg = LauncherConfig::default();
                    let mut untouched = picked.clone();
                    apply_preset(preset, &hw, &mut cfg, &mut untouched);
                    assert_eq!(cfg, LauncherConfig::default());
                    assert_eq!(written(&untouched), written(&picked));
                    continue;
                }
                let after = |gfx: &GraphicsSettings| {
                    let (mut cfg, mut gfx) = (LauncherConfig::default(), gfx.clone());
                    apply_preset(preset, &hw, &mut cfg, &mut gfx);
                    written(&gfx)
                };
                let (from_default, from_picked) = (after(&GraphicsSettings::default()), after(&picked));
                let keys = preset_keys(preset);
                for (key, value) in from_picked.entries() {
                    let place = format!("{} {preset:?} {key}", hw.gpu_name);
                    if keys.contains(&key.as_str()) {
                        assert_eq!(from_default.get(&key), Some(value), "{place}: set whatever was there");
                    } else if !ENGINE_LOWEST_KEYS.contains(&key.as_str()) {
                        assert_eq!(written(&picked).get(&key), Some(value), "{place}: left as it was");
                    }
                }
            }
        }
    }

    #[test]
    fn the_launcher_writes_through_a_file_of_its_own() {
        let dir = std::env::temp_dir().join(format!("legend_ini_tmp_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let path = dir.join("settings.ini");
        // The game is writing the file at the same time.
        fs::write(dir.join("settings.ini.new"), "game").unwrap();
        let mut ini = SettingsIniFile::default();
        ini.set("upscaler", "dlss", IniSection::Picture);
        ini.save(&path).unwrap();
        ini.save(&path).unwrap();
        assert_eq!(SettingsIniFile::load_or_default(&path).unwrap(), ini);
        assert_eq!(fs::read_to_string(dir.join("settings.ini.new")).unwrap(), "game");
        let mut names: Vec<_> = fs::read_dir(&dir).unwrap().map(|e| e.unwrap().file_name()).collect();
        names.sort();
        assert_eq!(names, ["settings.ini", "settings.ini.new"]);
        // A failed save leaves nothing behind either.
        let blocked = dir.join("blocked.ini");
        fs::create_dir_all(blocked.join("inside")).unwrap();
        assert!(ini.save(&blocked).is_err());
        assert_eq!(fs::read_dir(&dir).unwrap().count(), 3);
        fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn u07_preset_migration_updates_active_preset_and_leaves_custom_untouched() {
        let gpu_16gb = nvidia("NVIDIA GeForce RTX 4080", 16, true);

        // 1. Existing user on Legend Series X Pro with old revision 0 gets upgraded,
        //    while personal settings stay untouched.
        let mut cfg = LauncherConfig {
            active_preset: Some(HardwarePreset::HighQualitySeriesX1440p),
            active_preset_revision: 0,
            hdr10: true,
            hdr_paper_white_nits: 260,
            skip_game_intro: true,
            disable_dof: true,
            ray_reconstruction: true,
            allow_tearing: true,
            ..LauncherConfig::default()
        };
        let mut gfx = GraphicsSettings {
            language: "german".to_owned(),
            hud_scale: "0.85".to_owned(),
            exposure: "+0.25".to_owned(),
            audio_buffer: "high".to_owned(),
            rt_local_shadows: "default".to_owned(),
            ..GraphicsSettings::default()
        };
        let migrated = migrate_active_preset_if_needed(&gpu_16gb, &mut cfg, &mut gfx);
        assert_eq!(migrated, Some(HardwarePreset::HighQualitySeriesX1440p));
        assert_eq!(cfg.active_preset_revision, crate::config::CURRENT_PRESET_REVISION);
        assert_eq!(gfx.rt_local_shadows, "high");
        assert_eq!(gfx.language, "german");
        assert_eq!(gfx.hud_scale, "0.85");
        assert_eq!(gfx.exposure, "+0.25");
        assert_eq!(gfx.audio_buffer, "high");
        assert!(cfg.hdr10 && cfg.skip_game_intro && cfg.disable_dof && cfg.ray_reconstruction && cfg.allow_tearing);
        assert_eq!(cfg.hdr_paper_white_nits, 260);

        // Calling again at the current revision is a no-op.
        assert_eq!(migrate_active_preset_if_needed(&gpu_16gb, &mut cfg, &mut gfx), None);

        // 2. Custom user (active_preset == None) is NEVER overwritten on update.
        let mut custom_cfg = LauncherConfig {
            active_preset: None,
            active_preset_revision: 0,
            ..LauncherConfig::default()
        };
        let mut custom_gfx = GraphicsSettings {
            upscaler_mode: "performance".to_owned(),
            rt_local_shadows: "default".to_owned(),
            ..GraphicsSettings::default()
        };
        assert_eq!(
            migrate_active_preset_if_needed(&gpu_16gb, &mut custom_cfg, &mut custom_gfx),
            None
        );
        assert_eq!(custom_gfx.upscaler_mode, "performance");
        assert_eq!(custom_gfx.rt_local_shadows, "default");
    }

    #[test]
    fn u07_native_4k_ultra_pool_warning_triggers_only_for_native_4k_with_ultra_overrides() {
        let ini_ultra = SettingsIniFile::parse(
            "[picture]\nresolution = 3840x2160\nupscaler = dlss\nupscaler_mode = native\n\
             [untested]\nlocal_shadow_quality = ultra\nglobal_illumination_quality = ultra\n",
        );
        let mut gfx = GraphicsSettings::from_ini(&ini_ultra);
        let (x, s) = (ConsoleProfile::SeriesX, ConsoleProfile::SeriesS);
        let small = 12 << 30;
        // Native 4K (DLAA) + 2 Ultra keys -> warn!
        assert!(native_4k_ultra_pool_warning(&gfx, &ini_ultra, x, small));

        // The pool is large enough at exactly this output on Series X from 16 GB on (an RTX 4080
        // reports 16,050 MiB): no warning there, and still one everywhere else.
        assert!(!native_4k_ultra_pool_warning(&gfx, &ini_ultra, x, 16_050 << 20));
        assert!(native_4k_ultra_pool_warning(&gfx, &ini_ultra, s, 16_050 << 20));
        assert!(native_4k_ultra_pool_warning(&gfx, &ini_ultra, x, 15_999_999_999));
        gfx.resolution = "5120x2160".to_owned();
        assert!(native_4k_ultra_pool_warning(&gfx, &ini_ultra, x, 24 << 30));
        gfx.resolution = "3840x2160".to_owned();

        // 4K output with DLSS Ultra Quality (2960x1664 internal) -> safe (no warn)!
        gfx.upscaler_mode = "ultra quality".to_owned();
        assert!(!native_4k_ultra_pool_warning(&gfx, &ini_ultra, x, small));

        // Native 4K with upscaler = off -> warn!
        gfx.upscaler = "off".to_owned();
        assert!(native_4k_ultra_pool_warning(&gfx, &ini_ultra, x, small));

        // 1440p native + Ultra -> safe (no warn)!
        gfx.resolution = "2560x1440".to_owned();
        assert!(!native_4k_ultra_pool_warning(&gfx, &ini_ultra, x, small));

        // Native 4K without Ultra overrides (e.g. Legend Series X Pro default / rt_local_shadows=high) -> no warn!
        let ini_high = SettingsIniFile::parse(
            "[picture]\nresolution = 3840x2160\nupscaler = off\n[untested]\nrt_local_shadows = high\n",
        );
        let gfx_high = GraphicsSettings::from_ini(&ini_high);
        assert!(!native_4k_ultra_pool_warning(&gfx_high, &ini_high, x, small));
    }
}
