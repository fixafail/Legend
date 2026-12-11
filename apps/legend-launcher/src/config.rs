//! Persistent launcher configuration (`legend-launcher.json`), runtime path
//! discovery, and read-only title manifest inspection.

use std::fs;
use std::path::{Path, PathBuf};

use anyhow::{Context, Result};
use serde::{Deserialize, Serialize};

pub const LEGEND_VERSION: &str = env!("LEGEND_VERSION");
pub const LEGEND_GIT_SHA: &str = env!("LEGEND_GIT_SHA");
pub const DEFAULT_TITLE_ID: &str = "7952987A";
pub const REPO_URL: &str = "https://github.com/fixafail/Legend";
pub const COMMUNITY_URL: &str = "https://fluxer.fixafail.dev/";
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

/// Optional VRAM budget cap passed via `--card-budget <MB>`.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
pub enum CardBudget {
    #[default]
    Auto,
    FixedMb(u32),
}

impl CardBudget {
    pub const PRESETS: [Self; 5] = [
        Self::Auto,
        Self::FixedMb(8192),
        Self::FixedMb(10240),
        Self::FixedMb(12288),
        Self::FixedMb(16384),
    ];

    pub fn label(self) -> String {
        match self {
            Self::Auto => "Auto (Driver Budget)".to_owned(),
            Self::FixedMb(mb) => format!("{mb} MiB"),
        }
    }

    pub const fn megabytes(self) -> Option<u32> {
        match self {
            Self::Auto => None,
            Self::FixedMb(mb) => Some(mb),
        }
    }
}

/// Launcher-side configuration saved in `legend-launcher.json`.
#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct LauncherConfig {
    /// Path to `game_scarlett_master.exe` (strictly read-only!).
    pub game_exe: String,
    /// Optional explicit path to `larp.exe`. Empty means auto-detect.
    pub larp_exe: String,
    /// Optional explicit `LARP_DATA_DIR`. Empty means auto-resolve.
    pub data_dir: String,
    /// Optional explicit `LARP_CACHE_DIR`. Empty means auto-resolve.
    pub cache_dir: String,
    /// Optional explicit `LARP_DLSS_PATH`. Empty means `<larp_dir>/dlss`.
    pub dlss_path: String,
    /// Console profile (`series-x` / `series-s`).
    pub console: ConsoleProfile,
    /// Frame rate cap passed via `LARP_FRAME_RATE` (`"default"`, `"60"`, `"90"`, `"120"`, `"144"`, `"165"`, `"240"`, `"1000"`).
    pub frame_rate_cap: String,
    /// Optional `--card-budget <MB>` override.
    pub card_budget: CardBudget,
    /// Enable `LARP_CARD_TIMES=1` GPU zone timing diagnostics (reduces FPS).
    pub card_times_diag: bool,
    /// Check GitHub releases on launcher startup (non-blocking background thread).
    pub check_updates_on_startup: bool,
}

impl Default for LauncherConfig {
    fn default() -> Self {
        Self {
            game_exe: String::new(),
            larp_exe: String::new(),
            data_dir: String::new(),
            cache_dir: String::new(),
            dlss_path: String::new(),
            console: ConsoleProfile::SeriesX,
            frame_rate_cap: "default".to_owned(),
            card_budget: CardBudget::Auto,
            card_times_diag: false,
            check_updates_on_startup: true,
        }
    }
}

impl LauncherConfig {
    /// Returns the launcher's configuration file path (`legend-launcher.json`).
    pub fn config_path() -> PathBuf {
        if let Some(dir) = launcher_base_dir() {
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

    pub fn load() -> (Self, PathBuf) {
        let path = Self::config_path();
        let cfg = fs::read_to_string(&path)
            .ok()
            .and_then(|s| serde_json::from_str::<Self>(&s).ok())
            .unwrap_or_default();
        (cfg, path)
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
        fs::rename(&tmp, path).with_context(|| format!("replacing {}", path.display()))?;
        Ok(())
    }

    /// Resolves `larp.exe`, checking the configured path first, then standard
    /// locations beside `legend-launcher.exe`.
    pub fn resolved_larp_exe(&self) -> Option<PathBuf> {
        let trimmed = self.larp_exe.trim();
        if !trimmed.is_empty() {
            let p = PathBuf::from(trimmed);
            if p.is_file() {
                return Some(p);
            }
        }
        let mut candidates = Vec::with_capacity(8);
        if let Some(base) = launcher_base_dir() {
            candidates.push(base.join("larp.exe"));
            candidates.push(base.join("bin").join("larp.exe"));
            candidates.push(base.join("target").join("release").join("larp.exe"));
            if let Some(parent) = base.parent() {
                candidates.push(parent.join("larp.exe"));
                candidates.push(parent.join("bin").join("larp.exe"));
                candidates.push(parent.join("release").join("larp.exe"));
            }
        }
        if let Ok(cwd) = std::env::current_dir() {
            candidates.push(cwd.join("larp.exe"));
            candidates.push(cwd.join("target").join("release").join("larp.exe"));
        }
        candidates.into_iter().find(|c| c.is_file())
    }

    /// Resolves the package root folder (either parent of `bin\` or beside `larp.exe`/`legend-launcher.exe`).
    pub fn resolved_runtime_root(&self) -> PathBuf {
        if let Some(larp) = self.resolved_larp_exe()
            && let Some(dir) = larp.parent()
        {
            if dir
                .file_name()
                .is_some_and(|n| n.eq_ignore_ascii_case("bin"))
                && let Some(root) = dir.parent()
            {
                return root.to_path_buf();
            }
            return dir.to_path_buf();
        }
        launcher_base_dir().unwrap_or_else(|| PathBuf::from("."))
    }

    /// Resolves effective `LARP_DATA_DIR` (explicit config > env var > `<root>/data` if present > `%LOCALAPPDATA%\larp\data`).
    pub fn resolved_data_dir(&self) -> PathBuf {
        let trimmed = self.data_dir.trim();
        if !trimmed.is_empty() {
            return PathBuf::from(trimmed);
        }
        if let Some(env) = env_path("LARP_DATA_DIR") {
            return env;
        }
        let root_data = self.resolved_runtime_root().join("data");
        if root_data.is_dir() {
            return root_data;
        }
        default_larp_dir("data").unwrap_or(root_data)
    }

    /// Resolves effective `LARP_CACHE_DIR` (explicit config > env var > `<root>/cache` if present > `%LOCALAPPDATA%\larp\cache`).
    pub fn resolved_cache_dir(&self) -> PathBuf {
        let trimmed = self.cache_dir.trim();
        if !trimmed.is_empty() {
            return PathBuf::from(trimmed);
        }
        if let Some(env) = env_path("LARP_CACHE_DIR") {
            return env;
        }
        let root_cache = self.resolved_runtime_root().join("cache");
        if root_cache.is_dir() {
            return root_cache;
        }
        default_larp_dir("cache").unwrap_or(root_cache)
    }

    /// Resolves effective DLSS model directory.
    pub fn resolved_dlss_dir(&self) -> Option<PathBuf> {
        let trimmed = self.dlss_path.trim();
        if !trimmed.is_empty() {
            return Some(PathBuf::from(trimmed));
        }
        if let Some(env) = env_path("LARP_DLSS_PATH") {
            return Some(env);
        }
        if let Some(larp) = self.resolved_larp_exe()
            && let Some(dir) = larp.parent()
        {
            let beside = dir.join("dlss");
            if beside.is_dir() {
                return Some(beside);
            }
        }
        let root_bin = self.resolved_runtime_root().join("bin").join("dlss");
        if root_bin.is_dir() {
            return Some(root_bin);
        }
        None
    }

    /// Resolves effective logs directory (`<root>/logs` or `<data_dir>/logs`).
    pub fn resolved_logs_dir(&self) -> PathBuf {
        let root = self.resolved_runtime_root();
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

fn default_larp_dir(name: &str) -> Option<PathBuf> {
    let base = std::env::var_os("LOCALAPPDATA")
        .filter(|v| !v.is_empty())
        .map(PathBuf::from)
        .filter(|p| p.is_absolute())?;
    Some(base.join("larp").join(name))
}

fn env_path(name: &str) -> Option<PathBuf> {
    let raw = std::env::var(name).ok()?;
    let trimmed = raw.trim().trim_matches('"').trim();
    (!trimmed.is_empty()).then(|| PathBuf::from(trimmed))
}

fn is_dir_writable(dir: &Path) -> bool {
    if !dir.is_dir() {
        return false;
    }
    let probe = dir.join(format!(".legend-write-probe-{}", std::process::id()));
    if fs::write(&probe, b"").is_ok() {
        let _ = fs::remove_file(&probe);
        true
    } else {
        false
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_title_id_from_manifest() {
        let xml = "<Game><TitleId>7952987a</TitleId></Game>";
        assert_eq!(parse_title_id(xml).as_deref(), Some("7952987A"));
        assert_eq!(parse_title_id("<Game><TitleId>0x1234ABCD</TitleId></Game>").as_deref(), Some("1234ABCD"));
        assert_eq!(parse_title_id("<Game><TitleId>0</TitleId></Game>"), None);
        assert_eq!(parse_title_id("<Game/>"), None);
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
