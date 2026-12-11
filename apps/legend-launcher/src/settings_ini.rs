//! Lossless, comment-preserving `settings.ini` reader/writer compatible with
//! `larp-game` and `larp-hle`, plus hardware-aware presets and configuration
//! safety warnings.

use std::borrow::Cow;
use std::fs;
use std::path::Path;

use anyhow::{Context, Result};

use crate::config::{CardBudget, ConsoleProfile, LauncherConfig};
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
    ("default", "Default (Performance)"),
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

pub const FRAME_GEN_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (Off)"),
    ("off", "Off"),
    ("2x", "2x (1 generated)"),
    ("3x", "3x (2 generated)"),
    ("4x", "4x (3 generated)"),
    ("5x", "5x (4 generated)"),
    ("6x", "6x (5 generated)"),
];

pub const FRAME_GENERATOR_CHOICES: &[(&str, &str)] = &[
    ("default", "Default (DLSS if available, else FSR)"),
    ("dlss", "NVIDIA DLSS FG"),
    ("fsr", "AMD FSR FG"),
    ("mvfg", "MVFG (Built-in, any GPU)"),
    ("ditto", "DittoSR FG"),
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

/// Section target inside `settings.ini`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum IniSection {
    Picture,
    Layer,
}

impl IniSection {
    const fn header(self) -> &'static str {
        match self {
            Self::Picture => "picture",
            Self::Layer => "layer",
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

        let header = format!("[{}]", section.header());
        if let Some(start) = self
            .lines
            .iter()
            .position(|l| l.trim().eq_ignore_ascii_case(&header))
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
            self.lines.push(header);
            self.lines.push(formatted);
        }
    }

    pub fn to_text(&self) -> String {
        let mut out = self.lines.join("\n");
        out.push('\n');
        out
    }

    /// Atomically writes `settings.ini` via temporary sibling file and rename.
    pub fn save(&self, path: &Path) -> Result<()> {
        if let Some(parent) = path.parent()
            && !parent.as_os_str().is_empty()
        {
            fs::create_dir_all(parent)
                .with_context(|| format!("creating {}", parent.display()))?;
        }
        let tmp = path.with_extension("ini.new");
        fs::write(&tmp, self.to_text())
            .with_context(|| format!("writing {}", tmp.display()))?;
        fs::rename(&tmp, path).with_context(|| format!("replacing {}", path.display()))?;
        Ok(())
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
        s.frame_generation = read_choice("frame_generation", FRAME_GEN_CHOICES);
        s.frame_generator = read_choice("frame_generator", FRAME_GENERATOR_CHOICES);
        s.texture_detail = read_choice("texture_detail", TEXTURE_DETAIL_CHOICES);
        s.motion_blur = read_choice("motion_blur", SWITCH_CHOICES);
        s.language = read_choice("language", LANGUAGE_CHOICES);
        s.first_person = read_choice("first_person", SWITCH_CHOICES);
        s.exposure = read_choice("exposure", EXPOSURE_CHOICES);
        s.hud_scale = read_choice("hud_scale", HUD_SCALE_CHOICES);
        s.hud_placement = read_choice("hud_placement", HUD_PLACEMENT_CHOICES);
        s.keep_graphics_pipelines = read_choice("keep_graphics_pipelines", KEEP_PIPELINES_CHOICES);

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
    }

    /// Returns `true` when `native` upscaler mode is paired with the `series-s` console profile.
    pub fn has_series_s_native_warning(&self, console: ConsoleProfile) -> bool {
        console == ConsoleProfile::SeriesS && self.upscaler_mode.eq_ignore_ascii_case("native")
    }

    /// Returns `true` when `keep_graphics_pipelines = on` on a system with <= 16 GiB RAM (or < 48 GiB).
    pub fn has_low_ram_pipeline_warning(&self, system_ram_gib: f64) -> bool {
        self.keep_graphics_pipelines.eq_ignore_ascii_case("on") && system_ram_gib <= 16.5
    }

    /// Returns `true` if a custom resolution is entered that is not one of the title's known presets.
    pub fn has_nonstandard_resolution_note(&self) -> bool {
        self.use_custom_resolution
            && !self.custom_resolution.trim().is_empty()
            && !RESOLUTION_CHOICES
                .iter()
                .any(|(k, _)| k.eq_ignore_ascii_case(self.custom_resolution.trim()))
    }
}

/// Validates a custom resolution string (`WxH` with sane bounds).
pub fn is_valid_custom_resolution(input: &str) -> bool {
    let trimmed = input.trim();
    if trimmed.eq_ignore_ascii_case("default") {
        return true;
    }
    let Some((w, h)) = trimmed.split_once(['x', 'X']) else {
        return false;
    };
    let (Ok(w), Ok(h)) = (w.trim().parse::<u32>(), h.trim().parse::<u32>()) else {
        return false;
    };
    (640..=7680).contains(&w) && (480..=4320).contains(&h)
}

/// One-click hardware-aware launcher presets.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HardwarePreset {
    AutoRecommended,
    HighQualitySeriesX1440p,
    Vram8GbSafeSeriesS,
    LowLatency,
}

impl HardwarePreset {
    pub const ALL: [Self; 4] = [
        Self::AutoRecommended,
        Self::HighQualitySeriesX1440p,
        Self::Vram8GbSafeSeriesS,
        Self::LowLatency,
    ];

    pub const fn title(self) -> &'static str {
        match self {
            Self::AutoRecommended => "Auto (Recommended)",
            Self::HighQualitySeriesX1440p => "High Quality (Series X · 1440p)",
            Self::Vram8GbSafeSeriesS => "8 GB VRAM Safe (Series S)",
            Self::LowLatency => "Low Latency",
        }
    }

    pub const fn subtitle(self) -> &'static str {
        match self {
            Self::AutoRecommended => "Tuned to detected GPU, VRAM, and RAM",
            Self::HighQualitySeriesX1440p => "Series X · 2560x1440 · Quality Upscaler",
            Self::Vram8GbSafeSeriesS => "Series S · 1080p · Reduced texture mips",
            Self::LowLatency => "Reflex Boost · FG Off · Performance scale",
        }
    }
}

/// Applies a hardware-aware preset to both `LauncherConfig` and `GraphicsSettings`.
pub fn apply_preset(
    preset: HardwarePreset,
    hw: &HardwareProbe,
    cfg: &mut LauncherConfig,
    gfx: &mut GraphicsSettings,
) {
    let preferred_upscaler = match hw.gpu_vendor {
        GpuVendor::Nvidia if hw.dlss_present => "dlss",
        GpuVendor::Nvidia => "default",
        GpuVendor::Amd | GpuVendor::Intel => "fsr",
        GpuVendor::Unknown => "default",
    };

    gfx.use_custom_resolution = false;
    gfx.custom_resolution.clear();

    match preset {
        HardwarePreset::AutoRecommended => {
            let vram_gib = hw.vram_gib();
            let ram_gib = hw.ram_gib();
            cfg.card_budget = CardBudget::Auto;
            cfg.frame_rate_cap = "default".to_owned();
            gfx.upscaler = preferred_upscaler.to_owned();
            gfx.frame_generation = "off".to_owned();
            gfx.frame_generator = "default".to_owned();
            gfx.motion_blur = "default".to_owned();
            gfx.reflex = if hw.gpu_vendor == GpuVendor::Nvidia {
                "on".to_owned()
            } else {
                "default".to_owned()
            };
            gfx.keep_graphics_pipelines = if ram_gib < 48.0 {
                "off".to_owned()
            } else {
                "default".to_owned()
            };

            if vram_gib > 0.0 && vram_gib < 10.0 {
                cfg.console = ConsoleProfile::SeriesS;
                gfx.resolution = "1920x1080".to_owned();
                gfx.upscaler_mode = if vram_gib <= 6.5 {
                    "performance".to_owned()
                } else {
                    "balanced".to_owned()
                };
                gfx.texture_detail = "1 level down".to_owned();
                gfx.upscaler_sharpening = "0.2".to_owned();
            } else if vram_gib >= 20.0 {
                cfg.console = ConsoleProfile::SeriesX;
                gfx.resolution = "3840x2160".to_owned();
                gfx.upscaler_mode = "quality".to_owned();
                gfx.texture_detail = "full".to_owned();
                gfx.upscaler_sharpening = "0.2".to_owned();
            } else {
                cfg.console = ConsoleProfile::SeriesX;
                gfx.resolution = "2560x1440".to_owned();
                gfx.upscaler_mode = "quality".to_owned();
                gfx.texture_detail = "full".to_owned();
                gfx.upscaler_sharpening = "0.2".to_owned();
            }
        }
        HardwarePreset::HighQualitySeriesX1440p => {
            cfg.console = ConsoleProfile::SeriesX;
            cfg.card_budget = CardBudget::Auto;
            cfg.frame_rate_cap = "default".to_owned();
            gfx.resolution = "2560x1440".to_owned();
            gfx.upscaler = preferred_upscaler.to_owned();
            gfx.upscaler_mode = "quality".to_owned();
            gfx.upscaler_sharpening = "0.2".to_owned();
            gfx.texture_detail = "full".to_owned();
            gfx.motion_blur = "off".to_owned();
            gfx.frame_generation = "off".to_owned();
            gfx.reflex = if hw.gpu_vendor == GpuVendor::Nvidia {
                "on".to_owned()
            } else {
                "default".to_owned()
            };
        }
        HardwarePreset::Vram8GbSafeSeriesS => {
            cfg.console = ConsoleProfile::SeriesS;
            cfg.card_budget = if hw.vram_gib() >= 8.5 {
                CardBudget::FixedMb(8192)
            } else {
                CardBudget::Auto
            };
            cfg.frame_rate_cap = "60".to_owned();
            gfx.resolution = "1920x1080".to_owned();
            gfx.upscaler = preferred_upscaler.to_owned();
            gfx.upscaler_mode = "balanced".to_owned();
            gfx.upscaler_sharpening = "0.2".to_owned();
            gfx.texture_detail = "1 level down".to_owned();
            gfx.frame_generation = "off".to_owned();
            gfx.keep_graphics_pipelines = "off".to_owned();
        }
        HardwarePreset::LowLatency => {
            let vram_gib = hw.vram_gib();
            cfg.console = if vram_gib > 0.0 && vram_gib < 10.0 {
                ConsoleProfile::SeriesS
            } else {
                ConsoleProfile::SeriesX
            };
            cfg.frame_rate_cap = "144".to_owned();
            gfx.resolution = if cfg.console == ConsoleProfile::SeriesS {
                "1920x1080".to_owned()
            } else {
                "2560x1440".to_owned()
            };
            gfx.upscaler = preferred_upscaler.to_owned();
            gfx.upscaler_mode = "performance".to_owned();
            gfx.upscaler_sharpening = "0.3".to_owned();
            gfx.reflex = "boost".to_owned();
            gfx.frame_generation = "off".to_owned();
            gfx.motion_blur = "off".to_owned();
        }
    }
}

#[cfg(test)]
mod tests {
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
    fn series_s_native_and_low_ram_warnings_trigger_accurately() {
        let mut gfx = GraphicsSettings {
            upscaler_mode: "native".to_owned(),
            ..GraphicsSettings::default()
        };
        assert!(gfx.has_series_s_native_warning(ConsoleProfile::SeriesS));
        assert!(!gfx.has_series_s_native_warning(ConsoleProfile::SeriesX));

        gfx.upscaler_mode = "quality".to_owned();
        assert!(!gfx.has_series_s_native_warning(ConsoleProfile::SeriesS));

        gfx.keep_graphics_pipelines = "on".to_owned();
        assert!(gfx.has_low_ram_pipeline_warning(16.0));
        assert!(!gfx.has_low_ram_pipeline_warning(64.0));
    }

    #[test]
    fn hardware_presets_adapt_to_vram_ram_and_vendor() {
        let hw_8gb_amd = HardwareProbe {
            gpu_name: "AMD Radeon RX 7600".to_owned(),
            gpu_vendor: GpuVendor::Amd,
            vram_bytes: 8 * 1024 * 1024 * 1024,
            ram_bytes: 16 * 1024 * 1024 * 1024,
            dlss_present: false,
            ..HardwareProbe::default()
        };
        let mut cfg = LauncherConfig::default();
        let mut gfx = GraphicsSettings::default();
        apply_preset(HardwarePreset::AutoRecommended, &hw_8gb_amd, &mut cfg, &mut gfx);
        assert_eq!(cfg.console, ConsoleProfile::SeriesS);
        assert_eq!(gfx.resolution, "1920x1080");
        assert_eq!(gfx.upscaler, "fsr");
        assert_eq!(gfx.upscaler_mode, "balanced");
        assert_eq!(gfx.texture_detail, "1 level down");
        assert_eq!(gfx.keep_graphics_pipelines, "off");

        let hw_24gb_nv = HardwareProbe {
            gpu_name: "NVIDIA GeForce RTX 4090".to_owned(),
            gpu_vendor: GpuVendor::Nvidia,
            vram_bytes: 24 * 1024 * 1024 * 1024,
            ram_bytes: 64 * 1024 * 1024 * 1024,
            dlss_present: true,
            ..HardwareProbe::default()
        };
        apply_preset(HardwarePreset::AutoRecommended, &hw_24gb_nv, &mut cfg, &mut gfx);
        assert_eq!(cfg.console, ConsoleProfile::SeriesX);
        assert_eq!(gfx.resolution, "3840x2160");
        assert_eq!(gfx.upscaler, "dlss");
        assert_eq!(gfx.upscaler_mode, "quality");
        assert_eq!(gfx.texture_detail, "full");
        assert_eq!(gfx.keep_graphics_pipelines, "default");

        apply_preset(HardwarePreset::LowLatency, &hw_24gb_nv, &mut cfg, &mut gfx);
        assert_eq!(gfx.reflex, "boost");
        assert_eq!(gfx.frame_generation, "off");
        assert_eq!(gfx.upscaler_mode, "performance");
        assert_eq!(cfg.frame_rate_cap, "144");
    }

    #[test]
    fn validates_custom_resolutions() {
        assert!(is_valid_custom_resolution("default"));
        assert!(is_valid_custom_resolution("2560x1080"));
        assert!(is_valid_custom_resolution("1920X1080"));
        assert!(!is_valid_custom_resolution("100x100"));
        assert!(!is_valid_custom_resolution("not-a-res"));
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
        gfx.apply_to_ini(&mut ini);
        ini.save(&path).unwrap();

        let reloaded = SettingsIniFile::load_or_default(&path).unwrap();
        let gfx2 = GraphicsSettings::from_ini(&reloaded);
        assert_eq!(gfx2, gfx);

        let _ = fs::remove_dir_all(&dir);
    }
}
