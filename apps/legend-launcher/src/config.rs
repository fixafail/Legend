// Adapted from fixafail/Razor 9a53a31, 4684b4b and skuza-oss/vodka (GPL-3.0-or-later). See CREDITS.md.
// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Legend[FAC] source file with adapted parts. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Persistent launcher configuration (`legend-launcher.json`), runtime path
//! discovery, and read-only title manifest inspection.

use std::fs;
use std::path::{Path, PathBuf};

use anyhow::{Context, Result};
use serde::{Deserialize, Serialize};

use crate::i18n::UiLang;
use crate::settings_ini::HardwarePreset;

pub const LEGEND_VERSION: &str = env!("LEGEND_VERSION");
pub const LEGEND_GIT_SHA: &str = env!("LEGEND_GIT_SHA");
pub const DEFAULT_TITLE_ID: &str = "7952987A";
pub const REPO_URL: &str = "https://github.com/fixafail/Legend";
pub const COMMUNITY_URL: &str = "https://fluxer.fixafail.dev/";
pub const NVIDIA_DLSS_URL: &str = "https://github.com/NVIDIA/DLSS/tree/main/lib/Windows_x86_64/rel";
pub const NVIDIA_STREAMLINE_URL: &str = "https://github.com/NVIDIA-RTX/Streamline/releases";
pub const RELEASES_API_URL: &str = "https://api.github.com/repos/fixafail/Legend/releases/latest";

/// Console profile passed via `--console`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "kebab-case")]
pub enum ConsoleProfile {
    #[default]
    SeriesX,
    SeriesS,
}

impl ConsoleProfile {
    pub const fn cli_arg(self) -> &'static str {
        match self {
            Self::SeriesX => "series-x",
            Self::SeriesS => "series-s",
        }
    }

    pub const fn label(self) -> &'static str {
        match self {
            Self::SeriesX => "Series X",
            Self::SeriesS => "Series S",
        }
    }
}

/// Startup display mode passed via `LARP_DISPLAY_MODE`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "kebab-case")]
pub enum DisplayMode {
    #[default]
    Borderless,
    Windowed,
}

impl DisplayMode {
    pub const fn cli_arg(self) -> &'static str {
        match self {
            Self::Borderless => "borderless",
            Self::Windowed => "windowed",
        }
    }

    pub const fn label(self) -> &'static str {
        match self {
            Self::Borderless => "Borderless Fullscreen",
            Self::Windowed => "Windowed",
        }
    }
}

/// Optional VRAM budget cap passed via `--card-budget <MB>`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
pub enum CardBudget {
    #[default]
    Auto,
    FixedMb(u32),
}

impl CardBudget {
    pub const fn megabytes(self) -> Option<u32> {
        match self {
            Self::Auto => None,
            Self::FixedMb(mb) => Some(mb),
        }
    }
}

/// Low-VRAM streamed texture dimension cap (`LARP_MAX_TEXTURE_DIM`).
/// `Auto` uses the launcher's hardware probe automatically:
/// - `<= 6.5 GiB` VRAM (e.g. GTX 1660 / RTX 2060 6 GB / 3050 Laptop) -> `512 px`
/// - `<= 10.0 GiB` VRAM (e.g. RTX 3060 8 GB / 3060 Ti / 3070 / 4060) -> `1024 px`
/// - `> 10.0 GiB` VRAM (12 GB / 16+ GB) -> `Off` (100% full bit-exact quality)
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "kebab-case")]
pub enum MaxTextureDim {
    #[default]
    Auto,
    Off,
    Px1024,
    Px512,
}

impl MaxTextureDim {
    pub const fn as_choice(self) -> &'static str {
        match self {
            Self::Auto => "auto",
            Self::Off => "off",
            Self::Px1024 => "1024",
            Self::Px512 => "512",
        }
    }

    pub fn from_choice(s: &str) -> Self {
        match s.trim().to_ascii_lowercase().as_str() {
            "off" | "0" | "full" => Self::Off,
            "1024" => Self::Px1024,
            "512" => Self::Px512,
            _ => Self::Auto,
        }
    }

    /// Resolves the concrete `LARP_MAX_TEXTURE_DIM` value (`0` = off) for the
    /// detected GPU VRAM in GiB.
    pub fn effective_dim(self, vram_gib: f64) -> u32 {
        match self {
            Self::Off => 0,
            Self::Px1024 => 1024,
            Self::Px512 => 512,
            Self::Auto => {
                if vram_gib > 0.0 && vram_gib <= 6.5 {
                    512
                } else if vram_gib > 0.0 && vram_gib <= 10.0 {
                    1024
                } else {
                    0
                }
            }
        }
    }

    /// Human-readable status shown in the launcher's Active Configuration Summary.
    pub fn summary_label(self, vram_gib: f64) -> String {
        let eff = self.effective_dim(vram_gib);
        match (self, eff) {
            (Self::Auto, 0) => "Auto -> Off (Full Quality)".to_owned(),
            (Self::Auto, d) => format!("Auto -> {d} px (Low-VRAM Mip-Skip Guard)"),
            (Self::Off, _) => "Off (Full Quality)".to_owned(),
            (_, d) => format!("{d} px (Manual Mip-Skip)"),
        }
    }
}

/// DLSS Super Resolution render preset passed via `LARP_DLSS_PRESET`.
/// `Auto` leaves the preset at NVIDIA's official `Default` (0), which in
/// DLSS 310.5+ selects Preset K for DLAA/Quality/Balanced, Preset M for
/// Performance, and Preset L for Ultra Performance.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "kebab-case")]
pub enum DlssPreset {
    #[default]
    Auto,
    K,
    M,
    L,
}

impl DlssPreset {
    pub const fn as_choice(self) -> &'static str {
        match self {
            Self::Auto => "auto",
            Self::K => "k",
            Self::M => "m",
            Self::L => "l",
        }
    }

    pub fn from_choice(s: &str) -> Self {
        match s.trim().to_ascii_lowercase().as_str() {
            "k" | "11" => Self::K,
            "m" | "13" => Self::M,
            "l" | "12" => Self::L,
            _ => Self::Auto,
        }
    }

    /// Returns `Some("K"|"M"|"L")` when manually overridden, or `None` for
    /// NVIDIA's per-mode official default (`0`).
    pub const fn env_value(self) -> Option<&'static str> {
        match self {
            Self::Auto => None,
            Self::K => Some("K"),
            Self::M => Some("M"),
            Self::L => Some("L"),
        }
    }
}

/// Transport backend used when NVIDIA DLSS Frame Generation is active
/// (`LARP_FG_BACKEND`). `Auto` selects NVIDIA's official Streamline SDK
/// whenever `streamline\` (interposer + plugins) is present, falling back
/// to direct NGX otherwise.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
#[serde(rename_all = "kebab-case")]
pub enum DlssFgBackend {
    #[default]
    Auto,
    Streamline,
    Ngx,
}

impl DlssFgBackend {
    pub const fn as_choice(self) -> &'static str {
        match self {
            Self::Auto => "auto",
            Self::Streamline => "streamline",
            Self::Ngx => "ngx",
        }
    }

    pub fn from_choice(s: &str) -> Self {
        match s.trim().to_ascii_lowercase().as_str() {
            "streamline" | "sl" => Self::Streamline,
            "ngx" => Self::Ngx,
            _ => Self::Auto,
        }
    }
}

/// Launcher-side configuration saved in `legend-launcher.json`.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
#[serde(default)]
pub struct LauncherConfig {
    /// Path to `game_scarlett_master.exe` (strictly read-only!).
    pub game_exe: String,
    /// Optional explicit `LARP_DATA_DIR`. Empty means auto-resolve.
    pub data_dir: String,
    /// Optional explicit `LARP_CACHE_DIR`. Empty means auto-resolve.
    pub cache_dir: String,
    /// Optional explicit `LARP_DLSS_PATH`. Empty means `<exe_dir>/dlss`.
    pub dlss_path: String,
    /// Console profile (`series-x` / `series-s`).
    pub console: ConsoleProfile,
    /// Startup display mode (`borderless` default for zero pillarbox bars, or `windowed`).
    pub display_mode: DisplayMode,
    /// Frame rate cap passed via `LARP_FRAME_RATE` (`"default"`, `"60"`, `"90"`, `"120"`, `"144"`, `"165"`, `"240"`, `"1000"`).
    pub frame_rate_cap: String,
    /// Optional `--card-budget <MB>` override.
    pub card_budget: CardBudget,
    /// Optional Low-VRAM max texture dimension passed via `LARP_MAX_TEXTURE_DIM`.
    /// Defaults to `Auto` so 4–8 GB GPUs receive zero-cost BCn mip-skip
    /// protection automatically while 12/16+ GB cards stay at full quality.
    pub max_texture_dim: MaxTextureDim,
    /// DLSS Super Resolution render preset (`Auto` = NVIDIA per-mode official default).
    pub dlss_preset: DlssPreset,
    /// DLSS Frame Generation transport (`Auto` = official Streamline SDK when installed).
    pub dlss_fg_backend: DlssFgBackend,
    /// Enable `LARP_CARD_TIMES=1` GPU zone timing diagnostics (reduces FPS).
    pub card_times_diag: bool,
    /// Check GitHub releases on launcher startup (non-blocking background thread).
    pub check_updates_on_startup: bool,
    /// `false` (default) = Tear-Free: the launcher passes the runtime's existing
    /// `LARP_NO_TEARING=1` for runs without frame generation. `true` keeps DXGI
    /// `ALLOW_TEARING` (lowest latency, and what G-SYNC / FreeSync need to follow
    /// the frame rate). Frame-generation runs always keep tearing allowed, since
    /// DLSS-G requires v-sync off and the FG pacers present at interval 0.
    pub allow_tearing: bool,
    pub hdr10: bool,
    #[serde(deserialize_with = "paper_white")]
    pub hdr_paper_white_nits: u32,
    pub skip_game_intro: bool,
    pub disable_dof: bool,
    /// Experimental, default off: DLSS Ray Reconstruction from the next start of the game
    /// (`LARP_RR=on`, `crate::ray_reconstruction`). No preset changes it.
    pub ray_reconstruction: bool,
    /// Experimental, default off: lets <= 8 GB VRAM GPUs output 2560x1440.
    /// The stability guard then requires DLSS / FSR at Performance (or Ultra
    /// Performance) and keeps frame generation off; without an upscaler the
    /// output stays at 1920x1080. The hardware presets switch it off again.
    pub unlock_1440p_low_vram: bool,
    /// Explicit Series X choice on small adapters. Never inferred from an imported file.
    #[serde(default)]
    pub original_on_small_card: bool,
    /// Launcher UI display language (`None` = detect OS language once on startup).
    pub ui_language: Option<UiLang>,
    /// Last one-click preset applied from the Play screen (also drives
    /// opt-in preset migrations across Legend releases).
    pub active_preset: Option<HardwarePreset>,
    /// Revision of Legend's built-in preset definitions that last wrote
    /// `active_preset`. Starts at `0` for older config files so preset users
    /// automatically receive newly verified preset improvements on update
    /// while custom (`active_preset == None`) configs stay untouched.
    pub active_preset_revision: u32,
    /// `active_preset` was set on an NVIDIA card without the DLSS files, so it took the
    /// upscaler for cards without DLSS (`settings_ini::give_preset_dlss`).
    pub preset_waits_for_dlss: bool,
    /// `Legend Max FPS` set the engine's quality levels to `low`
    /// (`settings_ini::ENGINE_LOWEST_KEYS`); the next preset gives them back.
    pub engine_lowest: bool,
    /// Legend's upscaler and frame generation from before OptiScaler was
    /// switched on, restored when OptiScaler is switched off again.
    pub optiscaler_saved: Option<SavedUpscale>,
}

/// Current revision of the built-in launcher preset definitions.
/// Bump whenever a release changes verified settings inside a built-in preset.
pub const CURRENT_PRESET_REVISION: u32 = 2;

/// Legend upscaler / frame generation choices kept while OptiScaler is active.
#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct SavedUpscale {
    pub upscaler: String,
    pub frame_generation: String,
}

pub const PAPER_WHITE_RANGE: std::ops::RangeInclusive<u32> = 80..=500;

fn paper_white<'de, D: serde::Deserializer<'de>>(d: D) -> Result<u32, D::Error> {
    Ok(u32::deserialize(d)?.clamp(*PAPER_WHITE_RANGE.start(), *PAPER_WHITE_RANGE.end()))
}

impl Default for LauncherConfig {
    fn default() -> Self {
        Self {
            game_exe: String::new(),
            data_dir: String::new(),
            cache_dir: String::new(),
            dlss_path: String::new(),
            console: ConsoleProfile::SeriesX,
            display_mode: DisplayMode::Borderless,
            frame_rate_cap: "default".to_owned(),
            card_budget: CardBudget::Auto,
            max_texture_dim: MaxTextureDim::Auto,
            dlss_preset: DlssPreset::Auto,
            dlss_fg_backend: DlssFgBackend::Auto,
            card_times_diag: false,
            check_updates_on_startup: true,
            allow_tearing: false,
            hdr10: false,
            hdr_paper_white_nits: 150,
            skip_game_intro: false,
            disable_dof: false,
            ray_reconstruction: false,
            unlock_1440p_low_vram: false,
            original_on_small_card: false,
            ui_language: None,
            active_preset: None,
            active_preset_revision: 0,
            preset_waits_for_dlss: false,
            engine_lowest: false,
            optiscaler_saved: None,
        }
    }
}

impl LauncherConfig {
    /// Returns the launcher's configuration file path (`legend-launcher.json`).
    pub fn config_path() -> PathBuf {
        if let Some(dir) = launcher_base_dir() {
            if contains_title(&dir) {
                return local_storage("legend-launcher.json");
            }
            let beside = dir.join("legend-launcher.json");
            // Keep portable config beside the executable when writable;
            // otherwise fall back to `%LOCALAPPDATA%\Legend\legend-launcher.json`.
            if beside.exists() || is_dir_writable(&dir) {
                return beside;
            }
        }
        if let Some(local) = std::env::var_os("LOCALAPPDATA").filter(|v| !v.is_empty()) {
            return PathBuf::from(local).join("Legend").join("legend-launcher.json");
        }
        PathBuf::from("legend-launcher.json")
    }

    /// Loads `legend-launcher.json` and reports whether a saved config file already existed on disk.
    pub fn load_with_status() -> (Self, PathBuf, bool) {
        let path = Self::config_path();
        // Preserve the previous settings of a direct installation, but save changes outside it.
        let source = launcher_base_dir()
            .filter(|dir| !path.exists() && contains_title(dir))
            .map(|dir| dir.join("legend-launcher.json"));
        match fs::read_to_string(source.as_ref().unwrap_or(&path))
            .ok()
            .and_then(|s| serde_json::from_str::<Self>(&s).ok())
        {
            Some(cfg) => (cfg, path, true),
            None => (Self::default(), path, false),
        }
    }

    pub fn save(&self, path: &Path) -> Result<()> {
        if let Some(parent) = path.parent()
            && !parent.as_os_str().is_empty()
        {
            fs::create_dir_all(parent)
                .with_context(|| format!("creating {}", parent.display()))?;
        }
        let json = serde_json::to_string_pretty(self)?;
        let tmp = path.with_extension("json.tmp");
        fs::write(&tmp, format!("{json}\n"))
            .with_context(|| format!("writing {}", tmp.display()))?;
        crate::settings_ini::rename_replacing(&tmp, path)?;
        Ok(())
    }

    /// Returns the unified `Legend.exe` executable path (the running binary itself).
    pub fn resolved_runtime_exe(&self) -> Option<PathBuf> {
        std::env::current_exe().ok().filter(|p| p.is_file())
    }

    /// Resolves the package root folder (beside `Legend.exe`).
    pub fn resolved_runtime_root(&self) -> PathBuf {
        launcher_base_dir().unwrap_or_else(|| PathBuf::from("."))
    }

    /// Resolves effective `LARP_DATA_DIR` (explicit config > env var > portable `<exe_dir>/data`
    /// when install folder is writable > `%LOCALAPPDATA%\Legend\data`).
    pub fn resolved_data_dir(&self) -> PathBuf {
        let trimmed = self.data_dir.trim();
        if !trimmed.is_empty() {
            return PathBuf::from(trimmed);
        }
        if let Some(env) = env_path("LARP_DATA_DIR") {
            return env;
        }
        self.automatic_storage("data")
    }

    fn direct_install(&self, root: &Path) -> bool {
        contains_title(root) || self.valid_game_exe().is_some_and(|game| {
            matches!((root.canonicalize(), game.canonicalize()), (Ok(dir), Ok(exe)) if exe.parent() == Some(&dir))
        })
    }

    fn automatic_storage(&self, name: &str) -> PathBuf {
        let root = self.resolved_runtime_root();
        // Check before accepting an existing directory or probing the root for write access.
        if self.direct_install(&root) {
            return local_storage(name);
        }
        let portable = root.join(name);
        if portable.is_dir() || is_dir_writable(&root) {
            return portable;
        }
        default_legend_dir(name).unwrap_or(portable)
    }

    /// Recheck at launch too: JSON, environment, junctions or the selected
    /// title can change after the folder picker was used.
    pub fn checked_cache_dir(&self) -> Result<PathBuf> {
        let dir = self.resolved_runtime_root().join(self.resolved_cache_dir());
        self.check_cache_path(&dir)?;
        for leaf in ["images", "shaders", "pipelines", "dstorage"] {
            self.check_cache_path(&dir.join(leaf))?;
        }
        Ok(dir)
    }

    pub fn check_cache_path(&self, path: &Path) -> Result<()> {
        self.clear_of_title(path, "cache", Some(&self.resolved_runtime_root()))
    }

    /// Checks that Legend may make `path`, its `what` folder, and write there: not inside the
    /// title's, also not by way of a link or from a Legend that is in there itself, and not where
    /// that cannot be told.
    pub fn outside_title(&self, path: &Path, what: &str) -> Result<()> {
        self.clear_of_title(path, what, None)
    }

    /// [`Self::outside_title`]; a Legend in `port` may have its folder below itself, also where it
    /// was put into a folder inside the title's.
    fn clear_of_title(&self, path: &Path, what: &str, port: Option<&Path>) -> Result<()> {
        // Canonicalize the nearest existing ancestor even on a cold cache.
        // Never allow a missing component to conceal an unresolved parent jump.
        anyhow::ensure!(
            !path.components().any(|c| c == std::path::Component::ParentDir),
            "Choose a {what} folder without parent traversal"
        );
        let mut existing = path;
        while !existing.try_exists()? {
            anyhow::ensure!(!existing.is_symlink(), "The {what} path contains a broken link");
            existing = existing.parent().with_context(|| format!("Cannot locate the {what} folder's drive"))?;
        }
        let resolved = existing.canonicalize()?;
        anyhow::ensure!(resolved.is_dir(), "The {what} path must be a directory");
        let key = |p: &Path| PathBuf::from(p.to_string_lossy().to_lowercase());
        let candidate = key(&resolved.join(path.strip_prefix(existing)?));
        let port = port.map(|p| p.canonicalize()).transpose()?.map(|p| key(&p));
        // Only a distinct installed port can own a folder inside a title tree.
        // Compare resolved paths so a junction out to the assets cannot inherit the exception.
        let allowed = |root: &Path| {
            let game = key(root);
            if game.starts_with(&candidate) {
                return false;
            }
            let own_port = |port: &PathBuf| *port != game && port.starts_with(&game) && candidate.starts_with(port);
            !candidate.starts_with(&game) || port.as_ref().is_some_and(own_port)
        };
        for root in resolved.ancestors().filter(|p| contains_title(p)) {
            anyhow::ensure!(allowed(root), "Choose a {what} folder outside the game assets");
        }
        if let Some(game) = self.valid_game_exe()
            && let Some(root) = game.canonicalize()?.parent()
        {
            anyhow::ensure!(allowed(root), "Choose a {what} folder outside the game assets");
        }
        Ok(())
    }

    pub fn choose_cache(&mut self, folder: Option<&Path>) -> Result<()> {
        let mut next = self.clone();
        next.cache_dir = match folder {
            Some(p) => p.to_str().context("Cache path is not valid Unicode")?.to_owned(),
            None => String::new(),
        };
        next.checked_cache_dir()?;
        self.cache_dir = next.cache_dir;
        Ok(())
    }

    /// Resolves effective `LARP_CACHE_DIR` (explicit config > env var > portable `<exe_dir>/cache`
    /// when install folder is writable > `%LOCALAPPDATA%\Legend\cache`).
    pub fn resolved_cache_dir(&self) -> PathBuf {
        let trimmed = self.cache_dir.trim();
        if !trimmed.is_empty() {
            return PathBuf::from(trimmed);
        }
        if let Some(env) = env_path("LARP_CACHE_DIR") {
            return env;
        }
        self.automatic_storage("cache")
    }

    /// Resolves effective DLSS model directory. As a full path: the game runs in Legend's folder, the
    /// launcher wherever it was started.
    pub fn resolved_dlss_dir(&self) -> Option<PathBuf> {
        let root = self.resolved_runtime_root();
        let trimmed = self.dlss_path.trim();
        if !trimmed.is_empty() {
            return Some(root.join(trimmed));
        }
        if let Some(env) = env_path("LARP_DLSS_PATH") {
            return Some(root.join(env));
        }
        self.dlss_dir_at(&root, &local_storage("dlss"))
    }

    /// The DLSS folder there is for a Legend in `root`; `own` is the one in the user's profile, for
    /// a Legend anywhere in the title's folder, where it creates none. One there counts if the player
    /// put a library in: Legend could never fill an empty one.
    fn dlss_dir_at(&self, root: &Path, own: &Path) -> Option<PathBuf> {
        let filled = |dir: &Path| crate::dlss_install::ALL.iter().any(|library| dir.join(library.name).is_file());
        let mut beside = [root.join("dlss"), root.join("bin").join("dlss")].into_iter();
        beside
            .find(|dir| dir.is_dir() && (filled(dir) || self.outside_title(dir, "dlss").is_ok()))
            .or_else(|| Some(self.new_dlss_dir(root, own)).filter(|dir| dir == own && dir.is_dir()))
    }

    /// The full path of the folder the game looks in for NVIDIA's DLSS libraries, or will once it
    /// is made. [`Self::outside_title`] says whether Legend may write there.
    pub fn dlss_target(&self) -> PathBuf {
        self.resolved_dlss_dir()
            .unwrap_or_else(|| self.new_dlss_dir(&self.resolved_runtime_root(), &local_storage("dlss")))
    }

    /// Where the DLSS folder of a Legend in `root` is made, if there is none: there, or in `own`
    /// where Legend may not write there.
    fn new_dlss_dir(&self, root: &Path, own: &Path) -> PathBuf {
        Some(root.join("dlss")).filter(|dir| self.outside_title(dir, "dlss").is_ok()).unwrap_or_else(|| own.to_owned())
    }

    /// Resolves a complete NVIDIA Streamline SDK directory containing
    /// `sl.interposer.dll` and all required DLSS-G/Reflex/PCL plugins.
    pub fn resolved_streamline_dir(&self) -> Option<PathBuf> {
        const REQUIRED: [&str; 5] = [
            "sl.interposer.dll",
            "sl.common.dll",
            "sl.dlss_g.dll",
            "sl.reflex.dll",
            "sl.pcl.dll",
        ];
        let has_all = |dir: &Path| REQUIRED.iter().all(|f| dir.join(f).is_file());
        if let Some(env) = env_path("LARP_STREAMLINE_DIR") {
            return has_all(&env).then_some(env);
        }
        let root = self.resolved_runtime_root();
        let mut candidates = vec![
            root.join("streamline"),
            root.join("bin").join("streamline"),
            root.join("dlss"),
        ];
        if let Some(dlss) = self.resolved_dlss_dir() {
            candidates.push(dlss);
        }
        candidates.into_iter().find(|d| has_all(d))
    }

    /// Resolves effective logs directory (`<root>/logs` or `<data_dir>/logs`).
    pub fn resolved_logs_dir(&self) -> PathBuf {
        let root = self.resolved_runtime_root();
        if self.direct_install(&root) {
            return local_storage("logs");
        }
        let root_logs = root.join("logs");
        if root_logs.is_dir() || is_dir_writable(&root) {
            return root_logs;
        }
        self.resolved_data_dir().join("logs")
    }

    /// Reads the 8-hex-digit `<TitleId>` from the game directory's `MicrosoftGame.config`
    /// (strictly read-only!), falling back to `7952987A`.
    pub fn resolved_title_id(&self) -> String {
        let trimmed = self.game_exe.trim();
        if !trimmed.is_empty() {
            let exe = Path::new(trimmed);
            if let Some(game_dir) = exe.parent() {
                let manifest = game_dir.join("MicrosoftGame.config");
                if let Ok(text) = fs::read_to_string(&manifest)
                    && let Some(id) = parse_title_id(&text)
                {
                    return id;
                }
            }
        }
        DEFAULT_TITLE_ID.to_owned()
    }

    /// Where the runtime saves `controls.ini` (`default_controls_save_path` in
    /// `larp-hle`'s mouse module): `LARP_CONTROLS_INI`, else beside the
    /// executable (or beside its `bin` folder). It is also the first place
    /// the runtime reads it from after `LARP_CONTROLS_INI`.
    pub fn resolved_controls_ini(&self) -> PathBuf {
        if let Some(explicit) = env_path("LARP_CONTROLS_INI") {
            return explicit;
        }
        let exe_dir = launcher_base_dir().unwrap_or_else(|| PathBuf::from("."));
        let root = if exe_dir.file_name().is_some_and(|n| n.eq_ignore_ascii_case("bin")) {
            exe_dir.parent().map_or_else(|| exe_dir.clone(), Path::to_path_buf)
        } else {
            exe_dir
        };
        root.join("controls.ini")
    }

    /// Resolves `<data_dir>/<TITLE_ID>/settings.ini`.
    pub fn resolved_settings_ini(&self) -> PathBuf {
        self.resolved_data_dir()
            .join(self.resolved_title_id())
            .join("settings.ini")
    }

    /// Resolves the effective pipelines directory, honouring `LARP_PIPELINE_CACHE_DIR`
    /// and `settings.ini`'s `pipeline_cache_dir`.
    pub fn resolved_pipelines_dir(&self, settings_pipeline_dir: &str) -> PathBuf {
        if let Some(env) = env_path("LARP_PIPELINE_CACHE_DIR") {
            return env;
        }
        let trimmed = settings_pipeline_dir.trim().trim_matches('"').trim();
        if !trimmed.is_empty() && !trimmed.eq_ignore_ascii_case("default") {
            return PathBuf::from(trimmed);
        }
        self.resolved_cache_dir().join("pipelines")
    }

    /// Returns the game executable path if valid and present on disk.
    pub fn valid_game_exe(&self) -> Option<PathBuf> {
        let trimmed = self.game_exe.trim();
        if trimmed.is_empty() {
            return None;
        }
        let p = PathBuf::from(trimmed);
        p.is_file().then_some(p)
    }
}

/// Formats `v0.1.0 · 85fb177` for UI headers.
pub fn version_badge() -> String {
    format!("v{LEGEND_VERSION} · {LEGEND_GIT_SHA}")
}

/// Formats `LEGEND v0.1.0 (85fb177)` for the C64 prestart HUD.
pub fn c64_hud_title() -> String {
    format!("LEGEND V{LEGEND_VERSION} ({LEGEND_GIT_SHA})").to_ascii_uppercase()
}

/// Extracts an 8-digit hex `<TitleId>` from a `MicrosoftGame.config` XML string.
pub fn parse_title_id(manifest: &str) -> Option<String> {
    let lower = manifest.to_ascii_lowercase();
    let start_tag = "<titleid>";
    let end_tag = "</titleid>";
    let start = lower.find(start_tag)? + start_tag.len();
    let end = start + lower[start..].find(end_tag)?;
    let raw = manifest[start..end].trim().trim_start_matches("0x").trim_start_matches("0X");
    let parsed = u32::from_str_radix(raw, 16).ok()?;
    (parsed != 0).then(|| format!("{parsed:08X}"))
}

/// Decodes a PNG byte slice into `(width, height, rgba8_bytes)`.
pub fn decode_png_rgba(bytes: &[u8]) -> Result<(u32, u32, Vec<u8>)> {
    let mut decoder = png::Decoder::new(std::io::Cursor::new(bytes));
    decoder.set_transformations(png::Transformations::EXPAND | png::Transformations::STRIP_16);
    let mut reader = decoder.read_info().context("reading PNG header")?;
    let mut buf = vec![0u8; reader.output_buffer_size()];
    let info = reader.next_frame(&mut buf).context("decoding PNG frame")?;
    let src = &buf[..info.buffer_size()];
    let rgba = match info.color_type {
        png::ColorType::Rgba => src.to_vec(),
        png::ColorType::Rgb => {
            let mut out = Vec::with_capacity((info.width * info.height * 4) as usize);
            for px in src.chunks_exact(3) {
                out.extend_from_slice(&[px[0], px[1], px[2], 255]);
            }
            out
        }
        png::ColorType::GrayscaleAlpha => {
            let mut out = Vec::with_capacity((info.width * info.height * 4) as usize);
            for px in src.chunks_exact(2) {
                out.extend_from_slice(&[px[0], px[0], px[0], px[1]]);
            }
            out
        }
        png::ColorType::Grayscale => {
            let mut out = Vec::with_capacity((info.width * info.height * 4) as usize);
            for &g in src {
                out.extend_from_slice(&[g, g, g, 255]);
            }
            out
        }
        other => anyhow::bail!("unsupported PNG color type: {other:?}"),
    };
    Ok((info.width, info.height, rgba))
}

fn launcher_base_dir() -> Option<PathBuf> {
    std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(Path::to_path_buf))
}

fn local_storage(name: &str) -> PathBuf {
    default_legend_dir(name).unwrap_or_else(|| std::env::temp_dir().join("Legend").join(name))
}

fn default_legend_dir(name: &str) -> Option<PathBuf> {
    let base = std::env::var_os("LOCALAPPDATA")
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
        .filter(|p| p.is_absolute())?;
    Some(base.join("Legend").join(name))
}

fn env_path(name: &str) -> Option<PathBuf> {
    let raw = std::env::var(name).ok()?;
    let trimmed = raw.trim().trim_matches('"').trim();
    (!trimmed.is_empty()).then(|| PathBuf::from(trimmed))
}

fn contains_title(dir: &Path) -> bool {
    dir.join("game_scarlett_master.exe").is_file()
}

fn is_dir_writable(dir: &Path) -> bool {
    if !dir.is_dir() || contains_title(dir) {
        return false;
    }
    crate::updater::probe_dir_writable(dir).is_ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn display_options_default_for_old_json_and_round_trip() {
        let mut cfg: LauncherConfig = serde_json::from_str(r#"{"frame_rate_cap":"90"}"#).unwrap();
        assert_eq!(cfg.frame_rate_cap, "90");
        assert!(!cfg.hdr10 && !cfg.skip_game_intro && !cfg.disable_dof);
        assert_eq!(cfg.hdr_paper_white_nits, 150);
        cfg.hdr10 = true;
        cfg.skip_game_intro = true;
        cfg.disable_dof = true;
        for (requested, expected) in [(0, 80), (240, 240), (600, 500)] {
            cfg.hdr_paper_white_nits = requested;
            let loaded: LauncherConfig = serde_json::from_str(&serde_json::to_string(&cfg).unwrap()).unwrap();
            assert!(loaded.hdr10 && loaded.skip_game_intro && loaded.disable_dof);
            assert_eq!(loaded.hdr_paper_white_nits, expected);
        }
    }

    #[test]
    fn cache_choice_protects_game_and_resets_to_automatic() {
        let root = std::env::temp_dir().join(format!("legend-cache-picker-{}", std::process::id()));
        let title = root.join("title");
        let ssd = root.join("title-cache");
        fs::create_dir_all(&title).unwrap();
        fs::create_dir_all(&ssd).unwrap();
        let exe = title.join("game_scarlett_master.exe");
        fs::write(&exe, b"test").unwrap();
        let mut cfg = LauncherConfig::default();
        let automatic = cfg.resolved_cache_dir();
        assert!(cfg.choose_cache(Some(&title)).is_err());
        cfg.game_exe = exe.display().to_string();
        cfg.choose_cache(Some(&ssd)).unwrap();
        for bad in [&root, &title, &title.join("new"), &ssd.join("..").join("title")] {
            assert!(cfg.choose_cache(Some(bad)).is_err());
            assert_eq!(cfg.resolved_cache_dir(), ssd);
        }
        cfg.choose_cache(None).unwrap();
        assert_eq!(cfg.resolved_cache_dir(), automatic);
        assert!(cfg.cache_dir.is_empty());
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn the_dlss_folder_is_never_made_in_the_games() {
        let base = std::env::temp_dir().join(format!("legend-dlss-target-{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        let (title, own) = (base.join("title"), base.join("profile").join("dlss"));
        fs::create_dir_all(title.join("sub")).unwrap();
        let exe = title.join("game_scarlett_master.exe");
        fs::write(&exe, b"test").unwrap();
        let cfg = LauncherConfig { game_exe: exe.display().to_string(), ..LauncherConfig::default() };

        // A Legend of its own folder: there, beside it or in bin.
        let port = base.join("Legend");
        fs::create_dir_all(&port).unwrap();
        assert_eq!(cfg.new_dlss_dir(&port, &own), port.join("dlss"));
        assert_eq!(cfg.dlss_dir_at(&port, &own), None);
        // Nor is the folder above the title's a problem.
        assert_eq!(cfg.new_dlss_dir(&base, &own), base.join("dlss"));
        // A Legend put into the title's folder, or into one in there: in the user's profile, and it
        // is found there again. The same where no game is chosen yet.
        let nested = title.join("sub");
        for cfg in [&cfg, &LauncherConfig::default()] {
            for inside in [&title, &nested, &nested.join("deeper")] {
                assert_eq!(cfg.new_dlss_dir(inside, &own), own, "{}", inside.display());
                assert_eq!(cfg.dlss_dir_at(inside, &own), None);
            }
        }
        fs::create_dir_all(&own).unwrap();
        assert_eq!(cfg.dlss_dir_at(&port, &own), None, "only for the one that needs it");
        for inside in [&title, &nested] {
            assert_eq!(cfg.dlss_dir_at(inside, &own), Some(own.clone()));
            // One in the title's folder is taken once the player has put a library in.
            let theirs = inside.join("dlss");
            fs::create_dir_all(&theirs).unwrap();
            assert_eq!(cfg.dlss_dir_at(inside, &own), Some(own.clone()));
            fs::write(theirs.join(crate::dlss_install::SUPER_RESOLUTION.name), b"theirs").unwrap();
            assert_eq!(cfg.dlss_dir_at(inside, &own), Some(theirs.clone()));
            fs::remove_dir_all(&theirs).unwrap();
            // To read. Nothing is written there, though the cache of a Legend in a folder of its own may be.
            assert!(cfg.outside_title(&theirs, "dlss").is_err());
            assert_eq!(cfg.clear_of_title(&inside.join("cache"), "cache", Some(inside)).is_ok(), *inside == nested);
        }
        fs::create_dir_all(port.join("bin").join("dlss")).unwrap();
        assert_eq!(cfg.dlss_dir_at(&port, &own), Some(port.join("bin").join("dlss")));
        fs::create_dir_all(port.join("dlss")).unwrap();
        assert_eq!(cfg.dlss_dir_at(&port, &own), Some(port.join("dlss")));

        // A folder the player named themselves is used for reading wherever it is, as a full path.
        let named = |dir: &Path| LauncherConfig { dlss_path: dir.display().to_string(), ..cfg.clone() };
        assert_eq!(named(&title.join("dlss")).dlss_target(), title.join("dlss"));
        assert_eq!(named(Path::new("dlss")).dlss_target(), cfg.resolved_runtime_root().join("dlss"));
        assert!(named(Path::new("dlss")).dlss_target().is_absolute());
        // What the launcher looks at and what the game is told are the same then too.
        assert_eq!(named(Path::new("dlss")).resolved_dlss_dir(), Some(cfg.resolved_runtime_root().join("dlss")));

        // Written is only outside the title's: not in it, not above it by a jump, not over a link.
        for bad in [&title, &title.join("dlss"), &title.join("sub").join("new"), &port.join("..").join("title"), &base] {
            assert!(cfg.outside_title(bad, "dlss").is_err(), "{}", bad.display());
        }
        for good in [port.join("dlss"), own, base.join("title-dlss")] {
            cfg.outside_title(&good, "dlss").unwrap();
        }
        #[cfg(windows)]
        {
            // A junction needs no rights of its own.
            let link = base.join("link");
            let made = std::process::Command::new("cmd.exe").args(["/d", "/c", "mklink", "/J"]).arg(&link).arg(&title).output().unwrap();
            assert!(made.status.success(), "{}", String::from_utf8_lossy(&made.stderr));
            for bad in [&link, &link.join("dlss"), &link.join("sub").join("dlss")] {
                assert!(cfg.outside_title(bad, "dlss").is_err(), "{}", bad.display());
            }
            // The title is seen by its file too, where no game is chosen.
            assert!(LauncherConfig::default().outside_title(&link.join("dlss"), "dlss").is_err());
            fs::remove_dir(&link).unwrap();
        }
        assert_eq!(fs::read_dir(&title).unwrap().count(), 2, "nothing new in the title's folder");
        fs::remove_dir_all(base).unwrap();
    }

    #[test]
    fn parses_title_id_from_manifest() {
        let xml = "<Game><TitleId>7952987a</TitleId></Game>";
        assert_eq!(parse_title_id(xml).as_deref(), Some("7952987A"));
        assert_eq!(parse_title_id("<Game><TitleId>0x1234ABCD</TitleId></Game>").as_deref(), Some("1234ABCD"));
        assert_eq!(parse_title_id("<Game><TitleId>0</TitleId></Game>"), None);
        assert_eq!(parse_title_id("<Game/>"), None);
    }

    #[test]
    fn v021_config_files_load_with_tear_free_default() {
        let old = r#"{"game_exe":"C:\\Games\\game_scarlett_master.exe","console":"series-x","frame_rate_cap":"144"}"#;
        let cfg: LauncherConfig = serde_json::from_str(old).unwrap();
        assert!(!cfg.allow_tearing, "configs saved by v0.2.x must load as Tear-Free");
        assert_eq!(cfg.frame_rate_cap, "144");
        assert_eq!(cfg.active_preset_revision, 0);

        let round = serde_json::to_string(&LauncherConfig {
            allow_tearing: true,
            active_preset_revision: CURRENT_PRESET_REVISION,
            ..cfg
        })
        .unwrap();
        let back: LauncherConfig = serde_json::from_str(&round).unwrap();
        assert!(back.allow_tearing, "Allow Tearing must persist: {round}");
        assert_eq!(back.active_preset_revision, CURRENT_PRESET_REVISION);
    }

    #[test]
    fn embeds_valid_banner_and_icon_pngs() {
        let (bw, bh, brgba) = decode_png_rgba(include_bytes!("../assets/ui/banner.png")).unwrap();
        assert_eq!((bw, bh), (1024, 368));
        assert_eq!(brgba.len(), (bw * bh * 4) as usize);

        let (iw, ih, irgba) = decode_png_rgba(include_bytes!("../assets/ui/icon.png")).unwrap();
        assert_eq!((iw, ih), (256, 256));
        assert_eq!(irgba.len(), (iw * ih * 4) as usize);
    }
}
