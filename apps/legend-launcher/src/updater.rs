// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Native Windows WinHTTP GitHub release checker and SHA-256 verified updater.
//!
//! - Zero OpenSSL dependencies: uses Windows native `WinHTTP` over HTTPS only.
//! - Fail-closed SHA-256 verification before extraction.
//! - Strict Zip-Slip and protected-user-data guards.
//! - Pure-Rust `--apply-update` handoff (zero batch/PowerShell scripts).

use std::cmp::Ordering;
use std::fs::{self, File};
use std::path::{Component, Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering as AtomicOrdering};
use std::time::{Duration, Instant};

use anyhow::{Context, Result, bail, ensure};
use serde::Deserialize;
use sha2::{Digest, Sha256};

use crate::config::{LEGEND_VERSION, RELEASES_API_URL};

/// Protected relative path components or filenames that an update MUST NEVER overwrite.
const PROTECTED_FILENAMES: &[&str] = &[
    "settings.ini",
    "legend-launcher.json",
    "controls.ini",
    "menu_style.ini",
    "game-dir.txt",
    // Player-installed OptiScaler settings (never part of a Legend release).
    "optiscaler.ini",
];

/// `dlss` and `streamline` hold NVIDIA's libraries, which the player adds and no release brings.
const PROTECTED_TOP_DIRS: &[&str] = &["data", "cache", "saves", "storage", "logs", "mods", "dlss", "streamline"];
/// The same two where the launcher also looks for them: in `bin`.
const PROTECTED_IN_BIN: &[&str] = &["dlss", "streamline"];

/// Semantic version (`vMAJOR.MINOR.PATCH[-prerelease]`).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SemVer {
    pub major: u64,
    pub minor: u64,
    pub patch: u64,
    pub pre: Option<String>,
}

impl SemVer {
    pub fn parse(input: &str) -> Option<Self> {
        let trimmed = input
            .trim()
            .strip_prefix('v')
            .or_else(|| input.trim().strip_prefix('V'))
            .unwrap_or(input.trim());
        // Strip optional build metadata `+...`.
        let without_build = trimmed.split_once('+').map_or(trimmed, |(a, _)| a);
        let (core, pre) = match without_build.split_once('-') {
            Some((c, p)) if !p.is_empty() => (c, Some(p.to_owned())),
            Some(_) => return None,
            None => (without_build, None),
        };
        let mut parts = core.split('.');
        let major = parts.next()?.parse::<u64>().ok()?;
        let minor = parts.next()?.parse::<u64>().ok()?;
        let patch = parts.next()?.parse::<u64>().ok()?;
        if parts.next().is_some() {
            return None;
        }
        Some(Self {
            major,
            minor,
            patch,
            pre,
        })
    }
}

impl Ord for SemVer {
    fn cmp(&self, other: &Self) -> Ordering {
        (self.major, self.minor, self.patch)
            .cmp(&(other.major, other.minor, other.patch))
            .then_with(|| match (&self.pre, &other.pre) {
                (None, None) => Ordering::Equal,
                (None, Some(_)) => Ordering::Greater, // Stable > prerelease.
                (Some(_), None) => Ordering::Less,
                (Some(a), Some(b)) => compare_prerelease(a, b),
            })
    }
}

impl PartialOrd for SemVer {
    fn partial_cmp(&self, other: &Self) -> Option<Ordering> {
        Some(self.cmp(other))
    }
}

fn compare_prerelease(a: &str, b: &str) -> Ordering {
    let mut ai = a.split('.');
    let mut bi = b.split('.');
    loop {
        match (ai.next(), bi.next()) {
            (None, None) => return Ordering::Equal,
            (None, Some(_)) => return Ordering::Less,
            (Some(_), None) => return Ordering::Greater,
            (Some(pa), Some(pb)) => {
                let ord = match (pa.parse::<u64>(), pb.parse::<u64>()) {
                    (Ok(na), Ok(nb)) => na.cmp(&nb),
                    (Ok(_), Err(_)) => Ordering::Less,
                    (Err(_), Ok(_)) => Ordering::Greater,
                    (Err(_), Err(_)) => pa.cmp(pb),
                };
                if ord != Ordering::Equal {
                    return ord;
                }
            }
        }
    }
}

#[derive(Debug, Clone)]
pub struct ReleaseAssetInfo {
    pub name: String,
    pub download_url: String,
    pub size: u64,
}

#[derive(Debug, Clone)]
pub struct ReleaseInfo {
    pub tag: String,
    pub version: SemVer,
    pub html_url: String,
    pub notes: String,
    pub zip_asset: Option<ReleaseAssetInfo>,
    pub checksum_asset: Option<ReleaseAssetInfo>,
}

#[derive(Debug, Clone)]
pub enum UpdateCheckState {
    Idle,
    Checking,
    UpToDate { latest_tag: String, notes: String },
    UpdateAvailable(ReleaseInfo),
    NoReleasePublished,
    OfflineOrError(String),
}

#[derive(Debug, Clone)]
pub enum InstallState {
    Idle,
    Working { stage: String, bytes_total: u64 },
    StagedReady { staging_dir: PathBuf, files_count: usize, relaunching: bool },
    Failed(String),
}

#[derive(Debug, Deserialize)]
struct GithubReleaseDto {
    tag_name: String,
    html_url: String,
    #[serde(default)]
    body: String,
    #[serde(default)]
    assets: Vec<GithubAssetDto>,
}

#[derive(Debug, Deserialize)]
struct GithubAssetDto {
    name: String,
    browser_download_url: String,
    #[serde(default)]
    size: u64,
}

/// Checks GitHub's latest release endpoint over native WinHTTP (short timeouts, non-blocking when called from a worker thread).
pub fn check_latest_release() -> UpdateCheckState {
    let current = SemVer::parse(LEGEND_VERSION).unwrap_or(SemVer {
        major: 0,
        minor: 1,
        patch: 0,
        pre: None,
    });

    let resp = match winhttp_get_bytes(RELEASES_API_URL, 3_000, 4_000, true, None) {
        Ok(r) => r,
        Err(e) => {
            return UpdateCheckState::OfflineOrError(format!(
                "Could not reach GitHub ({e})"
            ));
        }
    };

    match resp.status {
        404 => UpdateCheckState::NoReleasePublished,
        403 | 429 => UpdateCheckState::OfflineOrError(
            "GitHub API rate limit reached — try again later.".to_owned(),
        ),
        200 => match parse_release_json(&resp.body) {
            Ok(info) => {
                if info.version > current {
                    UpdateCheckState::UpdateAvailable(info)
                } else {
                    UpdateCheckState::UpToDate {
                        latest_tag: info.tag,
                        notes: info.notes,
                    }
                }
            }
            Err(e) => UpdateCheckState::OfflineOrError(format!("Invalid release metadata: {e}")),
        },
        code => UpdateCheckState::OfflineOrError(format!("GitHub returned HTTP {code}")),
    }
}

pub fn parse_release_json(bytes: &[u8]) -> Result<ReleaseInfo> {
    let dto: GithubReleaseDto =
        serde_json::from_slice(bytes).context("parsing GitHub release JSON")?;
    let version = SemVer::parse(&dto.tag_name)
        .with_context(|| format!("unsupported release version tag {:?}", dto.tag_name))?;

    let zip_asset = dto
        .assets
        .iter()
        .find(|a| {
            let low = a.name.to_ascii_lowercase();
            low.ends_with(".zip") && (low.contains("win") || low.contains("legend") || low.contains("x64"))
        })
        .or_else(|| {
            dto.assets
                .iter()
                .find(|a| a.name.to_ascii_lowercase().ends_with(".zip"))
        })
        .map(|a| ReleaseAssetInfo {
            name: a.name.clone(),
            download_url: a.browser_download_url.clone(),
            size: a.size,
        });

    let checksum_asset = zip_asset
        .as_ref()
        .and_then(|zip| {
            let exact = format!("{}.sha256", zip.name);
            dto.assets
                .iter()
                .find(|a| a.name.eq_ignore_ascii_case(&exact))
        })
        .or_else(|| {
            dto.assets.iter().find(|a| {
                let low = a.name.to_ascii_lowercase();
                low == "sha256sums.txt" || low == "sha256sums" || low.ends_with(".sha256")
            })
        })
        .map(|a| ReleaseAssetInfo {
            name: a.name.clone(),
            download_url: a.browser_download_url.clone(),
            size: a.size,
        });

    Ok(ReleaseInfo {
        tag: dto.tag_name,
        version,
        html_url: dto.html_url,
        notes: dto.body,
        zip_asset,
        checksum_asset,
    })
}

/// Parses an expected 64-hex SHA-256 digest for `target_filename` from a checksum file
/// (`SHA256SUMS.txt` or `<file>.sha256`).
pub fn parse_sha256_for_asset(checksum_text: &str, target_filename: &str) -> Option<String> {
    let mut single_bare_hash: Option<String> = None;
    let mut valid_lines = 0usize;

    for raw_line in checksum_text.trim_start_matches('\u{FEFF}').lines() {
        let line = raw_line.trim().trim_start_matches('\u{FEFF}');
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        valid_lines += 1;
        let mut parts = line.split_whitespace();
        let hash = parts.next()?;
        if !is_sha256_hex(hash) {
            continue;
        }
        if let Some(rest) = parts.next() {
            let candidate = rest.trim_start_matches('*');
            let base = Path::new(candidate)
                .file_name()
                .and_then(|n| n.to_str())
                .unwrap_or(candidate);
            if base.eq_ignore_ascii_case(target_filename) {
                return Some(hash.to_ascii_lowercase());
            }
        } else {
            single_bare_hash = Some(hash.to_ascii_lowercase());
        }
    }

    if valid_lines == 1 {
        single_bare_hash
    } else {
        None
    }
}

pub fn is_sha256_hex(s: &str) -> bool {
    s.len() == 64 && s.bytes().all(|b| b.is_ascii_hexdigit())
}

/// Computes lowercase hex SHA-256 digest of a byte slice.
pub fn sha256_hex(bytes: &[u8]) -> String {
    let digest = Sha256::digest(bytes);
    let mut out = String::with_capacity(64);
    for b in digest {
        use std::fmt::Write as _;
        let _ = write!(out, "{b:02x}");
    }
    out
}

/// Verifies `archive_bytes` against `expected_hex` (fail-closed!).
pub fn verify_sha256(archive_bytes: &[u8], expected_hex: &str) -> Result<()> {
    ensure!(
        is_sha256_hex(expected_hex),
        "invalid expected SHA-256 digest format"
    );
    let actual = sha256_hex(archive_bytes);
    ensure!(
        actual.eq_ignore_ascii_case(expected_hex),
        "SHA-256 mismatch: expected {}, got {}",
        expected_hex.to_ascii_lowercase(),
        actual
    );
    Ok(())
}

/// Validates a ZIP member relative path against Zip-Slip traversal, absolute/drive paths,
/// alternate data streams, and protected user-data files.
pub fn validate_archive_member_path(raw_name: &str) -> Result<PathBuf> {
    ensure!(!raw_name.is_empty(), "empty archive entry path");
    ensure!(
        !raw_name.starts_with('/') && !raw_name.starts_with('\\'),
        "archive entry has absolute root: {raw_name:?}"
    );
    ensure!(
        !raw_name.contains(':'),
        "archive entry contains drive or stream separator: {raw_name:?}"
    );

    let normalized = raw_name.replace('\\', "/");
    let mut clean = PathBuf::new();
    for part in normalized.split('/') {
        if part.is_empty() || part == "." {
            continue;
        }
        ensure!(part != "..", "Zip-Slip traversal rejected: {raw_name:?}");
        clean.push(part);
    }

    for comp in clean.components() {
        match comp {
            Component::Normal(_) => {}
            _ => bail!("unsafe archive path component in {raw_name:?}"),
        }
    }

    ensure!(!clean.as_os_str().is_empty(), "empty normalized path for {raw_name:?}");
    Ok(clean)
}

/// Returns `true` if a relative path refers to user data, saves, or launcher config
/// that updates MUST NEVER overwrite.
pub fn is_protected_user_path(rel_path: &Path) -> bool {
    let mut folders = rel_path.components().map(|c| match c {
        Component::Normal(name) => name.to_string_lossy().to_ascii_lowercase(),
        _ => String::new(),
    });
    let first = folders.next().unwrap_or_default();
    if PROTECTED_TOP_DIRS.contains(&first.as_str())
        || first == "bin" && folders.next().is_some_and(|second| PROTECTED_IN_BIN.contains(&second.as_str()))
    {
        return true;
    }
    if let Some(fname) = rel_path.file_name() {
        let low = fname.to_string_lossy().to_ascii_lowercase();
        if PROTECTED_FILENAMES.iter().any(|&f| f == low) {
            return true;
        }
    }
    false
}

/// Known runtime subdirectories that must NOT be stripped as a release wrapper folder.
const RUNTIME_SUBDIRS: &[&str] = &[
    "bin",
    "d3d12",
    "dlss",
    "fsr",
    "streamline",
    "shader-replace",
    "luts",
    "docs",
    "assets",
];

/// Detects a single top-level wrapper folder (e.g. `Legend-v0.2.0-win64/...`) shared by
/// every non-directory member in a release ZIP so updates apply in-place cleanly.
fn detect_common_root_prefix(paths: &[PathBuf]) -> Option<std::ffi::OsString> {
    let first_root = paths.first()?.components().next()?;
    let Component::Normal(root_name) = first_root else {
        return None;
    };
    let root_low = root_name.to_string_lossy().to_ascii_lowercase();
    if RUNTIME_SUBDIRS.iter().any(|&d| d == root_low) {
        return None;
    }
    let all_under_root = paths.iter().all(|p| {
        let mut comps = p.components();
        matches!(comps.next(), Some(Component::Normal(c)) if c == root_name)
            && comps.next().is_some()
    });
    all_under_root.then(|| root_name.to_os_string())
}

/// Extracts a verified ZIP archive into `staging_dir` while enforcing strict
/// Zip-Slip rejection, stripping any single release wrapper directory, and
/// skipping protected user-data paths.
pub fn extract_verified_zip(archive_bytes: &[u8], staging_dir: &Path) -> Result<usize> {
    if staging_dir.exists() {
        fs::remove_dir_all(staging_dir)
            .with_context(|| format!("cleaning staging dir {}", staging_dir.display()))?;
    }
    fs::create_dir_all(staging_dir)
        .with_context(|| format!("creating staging dir {}", staging_dir.display()))?;

    let cursor = std::io::Cursor::new(archive_bytes);
    let mut archive = zip::ZipArchive::new(cursor).context("opening release ZIP archive")?;

    // Pass 1: validate every entry path & reject symlinks before writing a single byte.
    let mut file_entries: Vec<(usize, PathBuf)> = Vec::new();
    for i in 0..archive.len() {
        let entry = archive.by_index(i).context("reading ZIP entry")?;
        if let Some(mode) = entry.unix_mode()
            && (mode & 0o170000) == 0o120000
        {
            bail!("symlink entry rejected in update archive: {:?}", entry.name());
        }
        let raw_name = entry.name().to_owned();
        if raw_name.ends_with('/') || raw_name.ends_with('\\') {
            let trimmed = raw_name.trim_end_matches(['/', '\\']);
            if !trimmed.is_empty() {
                let _ = validate_archive_member_path(trimmed)?;
            }
            continue;
        }
        let rel = validate_archive_member_path(&raw_name)?;
        file_entries.push((i, rel));
    }

    let only_paths: Vec<PathBuf> = file_entries.iter().map(|(_, p)| p.clone()).collect();
    let strip_root = detect_common_root_prefix(&only_paths);

    // Pass 2: extract validated non-protected entries into `staging_dir`.
    let mut extracted_files = 0usize;
    for (idx, raw_rel) in file_entries {
        let rel = if let Some(ref root) = strip_root {
            raw_rel
                .strip_prefix(root)
                .map(Path::to_path_buf)
                .unwrap_or(raw_rel)
        } else {
            raw_rel
        };
        if rel.as_os_str().is_empty() || is_protected_user_path(&rel) {
            continue;
        }

        let mut entry = archive.by_index(idx).context("re-opening ZIP entry")?;
        let dest = staging_dir.join(&rel);
        if let Some(parent) = dest.parent() {
            fs::create_dir_all(parent)
                .with_context(|| format!("creating {}", parent.display()))?;
        }
        let mut out = File::create(&dest)
            .with_context(|| format!("creating staged file {}", dest.display()))?;
        std::io::copy(&mut entry, &mut out)
            .with_context(|| format!("writing staged file {}", dest.display()))?;
        extracted_files += 1;
    }

    ensure!(
        extracted_files > 0,
        "release archive contained no installable files"
    );
    Ok(extracted_files)
}

/// Verifies that an install directory is writable before downloading into it.
pub(crate) fn probe_dir_writable(dir: &Path) -> Result<()> {
    fs::create_dir_all(dir)
        .with_context(|| format!("install directory is not accessible: {}", dir.display()))?;
    let (file, probe) = new_file(dir, ".legend-write-probe").with_context(|| {
        format!(
            "install directory {} is not writable (move Legend out of Program Files or run as Administrator)",
            dir.display()
        )
    })?;
    drop(file);
    let _ = fs::remove_file(&probe);
    Ok(())
}

/// A file of our own in `dir`, its name beginning with `stem`. It was not there before: one that is,
/// whosever it may be, is neither opened nor emptied, another name is taken.
pub(crate) fn new_file(dir: &Path, stem: &str) -> std::io::Result<(File, PathBuf)> {
    for nth in 0..100 {
        let path = dir.join(format!("{stem}-{}-{nth}.tmp", std::process::id()));
        match File::create_new(&path) {
            Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => {}
            made => return made.map(|file| (file, path)),
        }
    }
    Err(std::io::ErrorKind::AlreadyExists.into())
}

/// Validates that an asset URL uses HTTPS on an official GitHub / GitHub CDN host.
pub fn validate_github_https_url(url: &str) -> Result<()> {
    let (host, _, _) = parse_https_url(url)?;
    let low = host.to_ascii_lowercase();
    let allowed = low == "github.com"
        || low == "api.github.com"
        || low.ends_with(".github.com")
        || low.ends_with(".githubusercontent.com");
    ensure!(
        allowed,
        "refusing download from non-GitHub host {host:?}"
    );
    Ok(())
}

/// A request that ran into its time limit before the server had it: there is no answer, and not a
/// byte of one.
#[derive(Debug)]
struct NotSentInTime(u32);

impl std::fmt::Display for NotSentInTime {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "WinHttpSendRequest failed (err {})", self.0)
    }
}

impl std::error::Error for NotSentInTime {}

/// What `get` brings, asked a second time where the first request was [`NotSentInTime`]. On two
/// PCs the first download of the DLSS files ended there, and the next one went through at once.
fn once_more_if_not_sent<T>(mut get: impl FnMut() -> Result<T>) -> Result<T> {
    match get() {
        Err(e) if e.is::<NotSentInTime>() => get(),
        first => first,
    }
}

/// The body of a file on GitHub, over HTTPS. What it holds is the caller's to prove.
pub(crate) fn download_from_github(url: &str, progress_bytes: Arc<AtomicU64>) -> Result<Vec<u8>> {
    validate_github_https_url(url)?;
    let response =
        once_more_if_not_sent(|| winhttp_get_bytes(url, 5_000, 30_000, false, Some(progress_bytes.clone())))?;
    ensure!(response.status == 200, "GitHub answered HTTP {}", response.status);
    Ok(response.body)
}

/// Downloads, SHA-256 verifies, and stages a release into `<install_dir>/.legend-update-staging`.
/// Fails closed if install dir is not writable, URL host is untrusted, or checksum is missing/mismatched.
pub fn download_and_stage_release(
    release: &ReleaseInfo,
    install_dir: &Path,
    progress_bytes: Arc<AtomicU64>,
) -> Result<(PathBuf, usize)> {
    let zip_asset = release
        .zip_asset
        .as_ref()
        .context("release has no downloadable .zip asset")?;
    let checksum_asset = release.checksum_asset.as_ref().context(
        "release has no SHA256SUMS.txt or .sha256 asset — refusing unverified update",
    )?;

    probe_dir_writable(install_dir)?;
    validate_github_https_url(&checksum_asset.download_url)?;
    validate_github_https_url(&zip_asset.download_url)?;

    let csum_resp = winhttp_get_bytes(&checksum_asset.download_url, 5_000, 15_000, false, None)
        .context("fetching release SHA-256 checksums")?;
    ensure!(
        csum_resp.status == 200,
        "checksum download returned HTTP {}",
        csum_resp.status
    );
    let csum_text = String::from_utf8_lossy(&csum_resp.body);
    let expected_hash = parse_sha256_for_asset(&csum_text, &zip_asset.name).with_context(|| {
        format!(
            "checksum file {} does not list a valid SHA-256 for {}",
            checksum_asset.name, zip_asset.name
        )
    })?;

    let zip_resp = winhttp_get_bytes(
        &zip_asset.download_url,
        5_000,
        120_000,
        false,
        Some(progress_bytes),
    )
    .context("fetching release archive")?;
    ensure!(
        zip_resp.status == 200,
        "release archive download returned HTTP {}",
        zip_resp.status
    );

    verify_sha256(&zip_resp.body, &expected_hash)?;

    let staging_dir = install_dir.join(".legend-update-staging");
    let count = extract_verified_zip(&zip_resp.body, &staging_dir)?;
    Ok((staging_dir, count))
}

/// Internal applier copy filename skipped during tree copy.
const APPLIER_HELPER_NAME: &str = ".legend-applier.exe";

/// Spawns a pure-Rust handoff from inside `staging_dir` so `target_dir`'s launcher binary
/// is never locked by the applier itself. Never touches user data or saves.
pub fn spawn_apply_staged_update(staging_dir: &Path, install_dir: &Path) -> Result<()> {
    let applier_exe = if let Some(staged) = find_staged_launcher(staging_dir) {
        staged
    } else {
        // Copy current_exe into staging_dir so it never locks its own destination in install_dir.
        let current_exe = std::env::current_exe().context("locating running launcher executable")?;
        let helper = staging_dir.join(APPLIER_HELPER_NAME);
        fs::copy(&current_exe, &helper)
            .with_context(|| format!("preparing update applier {}", helper.display()))?;
        helper
    };
    let pid = std::process::id();

    let mut cmd = std::process::Command::new(&applier_exe);
    cmd.arg("--apply-update")
        .arg(staging_dir)
        .arg(install_dir)
        .arg(pid.to_string());
    cmd.spawn()
        .with_context(|| format!("launching update applier {}", applier_exe.display()))?;
    Ok(())
}

/// Executed when `legend-launcher.exe --apply-update <staging> <target> <parent_pid>` runs.
pub fn apply_staged_update_cli(staging_dir: &Path, target_dir: &Path, parent_pid: u32) -> Result<()> {
    wait_for_pid_exit(parent_pid, Duration::from_secs(15));
    let copy_res = copy_staged_tree_safely(staging_dir, target_dir);
    let my_pid = std::process::id();

    // Always relaunch the target launcher (passing --cleanup-staging so the temporary
    // staging folder is deleted cleanly once this applier process exits).
    if let Some(relaunch) = find_installed_launcher(target_dir) {
        let mut cmd = std::process::Command::new(&relaunch);
        if copy_res.is_ok() {
            cmd.arg("--cleanup-staging")
                .arg(staging_dir)
                .arg(my_pid.to_string());
        }
        let _ = cmd.spawn();
    }

    if let Err(err) = copy_res {
        show_update_error_dialog(&format!(
            "Legend update could not finish replacing files in:\n{}\n\nReason:\n{err:#}\n\nYour saves and settings were not modified. Close any running larp.exe / Legend instance and retry.",
            target_dir.display()
        ));
        return Err(err);
    }
    Ok(())
}

/// Cleans up a `.legend-update-staging` directory after the update applier exits.
pub fn cleanup_staging_dir_safely(staging_dir: &Path, applier_pid: u32) {
    let is_expected_leaf = staging_dir
        .file_name()
        .and_then(|n| n.to_str())
        .is_some_and(|n| n.eq_ignore_ascii_case(".legend-update-staging"));
    if !is_expected_leaf || !staging_dir.is_dir() {
        return;
    }
    wait_for_pid_exit(applier_pid, Duration::from_secs(10));
    for _ in 0..10 {
        if fs::remove_dir_all(staging_dir).is_ok() || !staging_dir.exists() {
            break;
        }
        std::thread::sleep(Duration::from_millis(150));
    }
}

/// Appends `.legend-update.tmp` to the full filename (never clobbering sibling extensions).
fn temp_update_path(dst: &Path) -> PathBuf {
    let mut os = dst.as_os_str().to_os_string();
    os.push(".legend-update.tmp");
    PathBuf::from(os)
}

/// Copies files from `staging_dir` into `target_dir`, retrying briefly on transient Windows
/// file locks (AV / image teardown) and strictly refusing protected user paths.
pub fn copy_staged_tree_safely(staging_dir: &Path, target_dir: &Path) -> Result<usize> {
    let mut copied = 0usize;
    let mut stack = vec![PathBuf::new()];
    while let Some(rel_dir) = stack.pop() {
        let src_dir = staging_dir.join(&rel_dir);
        for entry in fs::read_dir(&src_dir).with_context(|| format!("reading {}", src_dir.display()))? {
            let entry = entry?;
            let fname = entry.file_name();
            if fname.to_string_lossy().eq_ignore_ascii_case(APPLIER_HELPER_NAME) {
                continue;
            }
            let rel = rel_dir.join(fname);
            if is_protected_user_path(&rel) {
                continue;
            }
            let src = entry.path();
            if src.is_dir() {
                stack.push(rel);
            } else if src.is_file() {
                let dst = target_dir.join(&rel);
                if let Some(parent) = dst.parent() {
                    fs::create_dir_all(parent)?;
                }
                let tmp = temp_update_path(&dst);
                fs::copy(&src, &tmp)
                    .with_context(|| format!("staging {}", dst.display()))?;

                let mut replaced = false;
                let mut last_err = None;
                for attempt in 0..30 {
                    match fs::rename(&tmp, &dst) {
                        Ok(()) => {
                            replaced = true;
                            break;
                        }
                        Err(e) => {
                            last_err = Some(e);
                            if attempt < 29 {
                                std::thread::sleep(Duration::from_millis(150));
                            }
                        }
                    }
                }
                if !replaced {
                    let _ = fs::remove_file(&tmp);
                    let err = last_err.unwrap_or_else(|| std::io::Error::other("rename failed"));
                    return Err(err).with_context(|| format!("replacing {}", dst.display()));
                }
                copied += 1;
            }
        }
    }
    Ok(copied)
}

fn find_staged_launcher(staging_dir: &Path) -> Option<PathBuf> {
    for rel in [
        Path::new("Legend-FAC.exe"),
        Path::new("LegendRun.exe"),
        Path::new("Legend.exe"),
        Path::new("legend-launcher.exe"),
        Path::new("bin").join("legend-launcher.exe").as_path(),
    ] {
        let p = staging_dir.join(rel);
        if p.is_file() {
            return Some(p);
        }
    }
    None
}

fn find_installed_launcher(target_dir: &Path) -> Option<PathBuf> {
    find_staged_launcher(target_dir)
}

#[cfg(windows)]
fn show_update_error_dialog(message: &str) {
    use windows_sys::Win32::UI::WindowsAndMessaging::{MB_ICONERROR, MB_OK, MessageBoxW};
    let text: Vec<u16> = message.encode_utf16().chain([0]).collect();
    let title: Vec<u16> = "Legend Updater Error\0".encode_utf16().collect();
    // SAFETY: Valid null-terminated UTF-16 strings passed to Win32 MessageBoxW.
    unsafe {
        MessageBoxW(std::ptr::null_mut(), text.as_ptr(), title.as_ptr(), MB_OK | MB_ICONERROR);
    }
}

#[cfg(not(windows))]
fn show_update_error_dialog(_message: &str) {}

#[cfg(windows)]
fn wait_for_pid_exit(pid: u32, timeout: Duration) {
    use windows_sys::Win32::Foundation::CloseHandle;
    use windows_sys::Win32::System::Threading::{
        OpenProcess, PROCESS_SYNCHRONIZE, WaitForSingleObject,
    };

    if pid == 0 {
        return;
    }
    // SAFETY: Valid Win32 synchronization handle wait.
    unsafe {
        let handle = OpenProcess(PROCESS_SYNCHRONIZE, 0, pid);
        if !handle.is_null() {
            let ms = timeout.as_millis().min(u32::MAX as u128) as u32;
            WaitForSingleObject(handle, ms);
            CloseHandle(handle);
        }
    }
    let _ = Instant::now();
}

#[cfg(not(windows))]
fn wait_for_pid_exit(_pid: u32, _timeout: Duration) {}

/// Strictly parses an `https://` URL into `(host, port, path_and_query)`.
pub fn parse_https_url(url: &str) -> Result<(String, u16, String)> {
    let rest = url
        .trim()
        .strip_prefix("https://")
        .context("only HTTPS URLs are permitted")?;
    let (authority, path) = match rest.find('/') {
        Some(idx) => (&rest[..idx], &rest[idx..]),
        None => (rest, "/"),
    };
    ensure!(!authority.is_empty(), "URL missing host");
    ensure!(!authority.contains('@'), "URL userinfo is not supported");
    let (host, port) = match authority.rsplit_once(':') {
        Some((h, p)) => (
            h.to_owned(),
            p.parse::<u16>().context("invalid URL port")?,
        ),
        None => (authority.to_owned(), 443u16),
    };
    ensure!(!host.is_empty(), "URL host is empty");
    Ok((host, port, path.to_owned()))
}

struct HttpResponse {
    status: u32,
    body: Vec<u8>,
}

#[cfg(windows)]
fn winhttp_get_bytes(
    url: &str,
    connect_timeout_ms: i32,
    receive_timeout_ms: i32,
    is_github_api: bool,
    progress_bytes: Option<Arc<AtomicU64>>,
) -> Result<HttpResponse> {
    use std::ffi::c_void;
    use windows_sys::Win32::Foundation::GetLastError;
    use windows_sys::Win32::Networking::WinHttp::{
        ERROR_WINHTTP_TIMEOUT, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_ADDREQ_FLAG_ADD, WINHTTP_FLAG_SECURE,
        WINHTTP_OPTION_REDIRECT_POLICY, WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP,
        WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_QUERY_STATUS_CODE, WinHttpAddRequestHeaders,
        WinHttpCloseHandle, WinHttpConnect, WinHttpOpen, WinHttpOpenRequest,
        WinHttpQueryDataAvailable, WinHttpQueryHeaders, WinHttpReadData, WinHttpReceiveResponse,
        WinHttpSendRequest, WinHttpSetOption, WinHttpSetTimeouts,
    };

    struct HandleGuard(*mut c_void);
    impl Drop for HandleGuard {
        fn drop(&mut self) {
            if !self.0.is_null() {
                // SAFETY: Valid WinHTTP handle owned by this guard.
                unsafe {
                    WinHttpCloseHandle(self.0);
                }
            }
        }
    }

    let (host, port, path) = parse_https_url(url)?;
    let wide = |s: &str| s.encode_utf16().chain([0]).collect::<Vec<u16>>();

    let ua = wide(&format!("Legend-Launcher/{LEGEND_VERSION}"));
    let session = HandleGuard(unsafe {
        WinHttpOpen(
            ua.as_ptr(),
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            std::ptr::null(),
            std::ptr::null(),
            0,
        )
    });
    ensure!(!session.0.is_null(), "WinHttpOpen failed (err {})", unsafe { GetLastError() });

    // Without them a server that says nothing would hold the download for ever.
    let timed = unsafe {
        WinHttpSetTimeouts(
            session.0,
            connect_timeout_ms,
            connect_timeout_ms,
            connect_timeout_ms,
            receive_timeout_ms,
        )
    };
    ensure!(timed != 0, "WinHttpSetTimeouts failed (err {})", unsafe { GetLastError() });

    let host_w = wide(&host);
    let conn = HandleGuard(unsafe { WinHttpConnect(session.0, host_w.as_ptr(), port, 0) });
    ensure!(!conn.0.is_null(), "WinHttpConnect failed (err {})", unsafe { GetLastError() });

    let verb_w = wide("GET");
    let path_w = wide(&path);
    let req = HandleGuard(unsafe {
        WinHttpOpenRequest(
            conn.0,
            verb_w.as_ptr(),
            path_w.as_ptr(),
            std::ptr::null(),
            std::ptr::null(),
            std::ptr::null(),
            WINHTTP_FLAG_SECURE,
        )
    });
    ensure!(!req.0.is_null(), "WinHttpOpenRequest failed (err {})", unsafe { GetLastError() });

    // Never downgrade HTTPS redirects to plain HTTP.
    let policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    let kept_secure = unsafe {
        WinHttpSetOption(
            req.0,
            WINHTTP_OPTION_REDIRECT_POLICY,
            (&policy as *const u32).cast::<c_void>(),
            std::mem::size_of::<u32>() as u32,
        )
    };
    ensure!(kept_secure != 0, "WinHttpSetOption(redirect policy) failed (err {})", unsafe { GetLastError() });

    let raw_headers = if is_github_api {
        "Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n"
    } else {
        "Accept: application/octet-stream, */*\r\n"
    };
    let headers = wide(raw_headers);
    let added = unsafe {
        WinHttpAddRequestHeaders(
            req.0,
            headers.as_ptr(),
            (headers.len() - 1) as u32,
            WINHTTP_ADDREQ_FLAG_ADD,
        )
    };
    ensure!(added != 0, "WinHttpAddRequestHeaders failed (err {})", unsafe { GetLastError() });

    let sent = unsafe {
        WinHttpSendRequest(
            req.0,
            std::ptr::null(),
            0,
            std::ptr::null(),
            0,
            0,
            0,
        )
    };
    if sent == 0 {
        let code = unsafe { GetLastError() };
        if code == ERROR_WINHTTP_TIMEOUT {
            return Err(NotSentInTime(code).into());
        }
        bail!("WinHttpSendRequest failed (err {code})");
    }

    let recv = unsafe { WinHttpReceiveResponse(req.0, std::ptr::null_mut()) };
    ensure!(recv != 0, "WinHttpReceiveResponse failed (err {})", unsafe { GetLastError() });

    let mut status_code = 0u32;
    let mut status_len = std::mem::size_of::<u32>() as u32;
    let ok_status = unsafe {
        WinHttpQueryHeaders(
            req.0,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            std::ptr::null(),
            (&mut status_code as *mut u32).cast::<c_void>(),
            &mut status_len,
            std::ptr::null_mut(),
        )
    };
    ensure!(ok_status != 0, "WinHttpQueryHeaders(status) failed (err {})", unsafe { GetLastError() });

    let mut body = Vec::new();
    // Cap downloaded response at 256 MiB for safety.
    const MAX_BYTES: usize = 256 * 1024 * 1024;
    loop {
        let mut avail = 0u32;
        if unsafe { WinHttpQueryDataAvailable(req.0, &mut avail) } == 0 {
            bail!("WinHttpQueryDataAvailable failed (err {})", unsafe { GetLastError() });
        }
        if avail == 0 {
            break;
        }
        let to_read = (avail as usize).min(64 * 1024);
        ensure!(
            body.len().saturating_add(to_read) <= MAX_BYTES,
            "response exceeds 256 MiB safety limit"
        );
        let mut chunk = vec![0u8; to_read];
        let mut read = 0u32;
        if unsafe {
            WinHttpReadData(
                req.0,
                chunk.as_mut_ptr().cast::<c_void>(),
                to_read as u32,
                &mut read,
            )
        } == 0
        {
            bail!("WinHttpReadData failed (err {})", unsafe { GetLastError() });
        }
        if read == 0 {
            break;
        }
        body.extend_from_slice(&chunk[..read as usize]);
        if let Some(counter) = &progress_bytes {
            counter.store(body.len() as u64, AtomicOrdering::Relaxed);
        }
    }

    Ok(HttpResponse {
        status: status_code,
        body,
    })
}

#[cfg(not(windows))]
fn winhttp_get_bytes(
    _url: &str,
    _connect_timeout_ms: i32,
    _receive_timeout_ms: i32,
    _is_github_api: bool,
    _progress_bytes: Option<Arc<AtomicU64>>,
) -> Result<HttpResponse> {
    bail!("WinHTTP updater is only available on Windows")
}

/// Helper for tests and verification: builds an in-memory uncompressed ZIP archive.
#[cfg(test)]
fn make_test_zip(entries: &[(&str, &[u8])]) -> Vec<u8> {
    use std::io::Write;
    use zip::write::SimpleFileOptions;
    let mut buf = std::io::Cursor::new(Vec::new());
    {
        let mut writer = zip::ZipWriter::new(&mut buf);
        let opts = SimpleFileOptions::default().compression_method(zip::CompressionMethod::Stored);
        for &(name, data) in entries {
            writer.start_file(name, opts).unwrap();
            writer.write_all(data).unwrap();
        }
        writer.finish().unwrap();
    }
    buf.into_inner()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn semver_parsing_and_ordering() {
        let v010 = SemVer::parse("v0.1.0").unwrap();
        let v011 = SemVer::parse("0.1.1").unwrap();
        let v020_beta1 = SemVer::parse("v0.2.0-beta.1").unwrap();
        let v020_beta2 = SemVer::parse("v0.2.0-beta.2").unwrap();
        let v020 = SemVer::parse("v0.2.0").unwrap();
        let v100 = SemVer::parse("V1.0.0+build42").unwrap();

        assert!(v010 < v011);
        assert!(v011 < v020_beta1);
        assert!(v020_beta1 < v020_beta2);
        assert!(v020_beta2 < v020);
        assert!(v020 < v100);
        assert!(SemVer::parse("not-a-version").is_none());
        assert!(SemVer::parse("1.2").is_none());
    }

    #[test]
    fn parses_sha256sums_and_rejects_mismatched_digest() {
        let payload = b"legend-verified-binary";
        let good = sha256_hex(payload);
        let sums = format!(
            "# release checksums\n\
             0000000000000000000000000000000000000000000000000000000000000000  other.zip\n\
             {good}  *legend-v0.2.0-win64.zip\n"
        );
        let parsed = parse_sha256_for_asset(&sums, "legend-v0.2.0-win64.zip").unwrap();
        assert_eq!(parsed, good);
        assert!(verify_sha256(payload, &parsed).is_ok());

        let tampered = b"legend-tampered-binary";
        assert!(verify_sha256(tampered, &parsed).is_err());
        assert!(parse_sha256_for_asset(&sums, "missing.zip").is_none());
    }

    #[test]
    fn rejects_zip_slip_and_preserves_protected_user_files() {
        assert!(validate_archive_member_path("../evil.exe").is_err());
        assert!(validate_archive_member_path("bin/../../evil.exe").is_err());
        assert!(validate_archive_member_path("/etc/passwd").is_err());
        assert!(validate_archive_member_path(r"C:\Windows\bad.dll").is_err());
        assert!(validate_archive_member_path("file.exe:stream").is_err());
        assert_eq!(
            validate_archive_member_path("bin/larp.exe").unwrap(),
            PathBuf::from("bin/larp.exe")
        );

        let bad_zip = make_test_zip(&[("../escape.txt", b"pwned")]);
        let stage = std::env::temp_dir().join(format!("legend-zipslip-{}", std::process::id()));
        assert!(extract_verified_zip(&bad_zip, &stage).is_err());
        let _ = fs::remove_dir_all(&stage);

        let mixed_zip = make_test_zip(&[
            ("bin/larp.exe", b"new-larp"),
            ("settings.ini", b"overwrite-attempt"),
            ("legend-launcher.json", b"overwrite-attempt"),
            ("data/7952987A/saves/slot0.sav", b"overwrite-attempt"),
            ("dlss/nvngx_dlssd.dll", b"overwrite-attempt"),
            ("Streamline/sl.interposer.dll", b"overwrite-attempt"),
            ("bin/dlss/nvngx_dlss.dll", b"overwrite-attempt"),
            ("Bin/StreamLine/sl.common.dll", b"overwrite-attempt"),
            ("README.txt", b"legend notes"),
        ]);
        let stage_ok = std::env::temp_dir().join(format!("legend-zipok-{}", std::process::id()));
        let count = extract_verified_zip(&mixed_zip, &stage_ok).unwrap();
        assert_eq!(count, 2);
        assert!(stage_ok.join("bin/larp.exe").is_file());
        assert!(stage_ok.join("README.txt").is_file());
        assert!(!stage_ok.join("settings.ini").exists());
        assert!(!stage_ok.join("legend-launcher.json").exists());
        assert!(!stage_ok.join("data").exists());
        // NVIDIA's libraries are the player's, also where a release's own folder is around them.
        assert!(!stage_ok.join("dlss").exists() && !stage_ok.join("Streamline").exists());
        assert!(!stage_ok.join("bin/dlss").exists() && !stage_ok.join("bin/streamline").exists());
        for (path, protected) in [("bin/dlss/x.dll", true), ("bin/larp.exe", false), ("bin/fsr/x.dll", false), ("other/dlss/x.dll", false)] {
            assert_eq!(is_protected_user_path(Path::new(path)), protected, "{path}");
        }
        let _ = fs::remove_dir_all(&stage_ok);

        let wrapped = make_test_zip(&[
            ("Legend-v0.4.1-win64/Legend-FAC.exe", b"new"),
            ("Legend-v0.4.1-win64/dlss/nvngx_dlss.dll", b"overwrite-attempt"),
        ]);
        assert_eq!(extract_verified_zip(&wrapped, &stage_ok).unwrap(), 1);
        assert!(stage_ok.join("Legend-FAC.exe").is_file() && !stage_ok.join("dlss").exists());
        let _ = fs::remove_dir_all(&stage_ok);
    }

    #[test]
    fn enforces_https_only_urls() {
        let (h, p, path) = parse_https_url(RELEASES_API_URL).unwrap();
        assert_eq!(h, "api.github.com");
        assert_eq!(p, 443);
        assert_eq!(path, "/repos/fixafail/Legend/releases/latest");
        assert!(parse_https_url("http://api.github.com/test").is_err());
        assert!(parse_https_url("file:///C:/Windows/win.ini").is_err());
    }

    #[test]
    fn parses_github_release_json_and_picks_zip_and_checksum_assets() {
        let json = br#"{
            "tag_name": "v0.2.0",
            "html_url": "https://github.com/fixafail/Legend/releases/tag/v0.2.0",
            "body": "Bug fixes and launcher.",
            "assets": [
                {
                    "name": "legend-v0.2.0-win64.zip",
                    "browser_download_url": "https://github.com/fixafail/Legend/releases/download/v0.2.0/legend-v0.2.0-win64.zip",
                    "size": 12345678
                },
                {
                    "name": "SHA256SUMS.txt",
                    "browser_download_url": "https://github.com/fixafail/Legend/releases/download/v0.2.0/SHA256SUMS.txt",
                    "size": 256
                }
            ]
        }"#;
        let info = parse_release_json(json).unwrap();
        assert_eq!(info.tag, "v0.2.0");
        assert_eq!(info.version, SemVer::parse("0.2.0").unwrap());
        assert_eq!(info.zip_asset.unwrap().name, "legend-v0.2.0-win64.zip");
        assert_eq!(info.checksum_asset.unwrap().name, "SHA256SUMS.txt");
    }

    #[test]
    fn staged_copy_updates_binaries_without_touching_user_config_or_saves() {
        let root = std::env::temp_dir().join(format!("legend-stage-copy-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let stage = root.join("stage");
        let target = root.join("install");
        fs::create_dir_all(stage.join("bin")).unwrap();
        fs::create_dir_all(stage.join("data").join("7952987A")).unwrap();
        fs::create_dir_all(target.join("bin")).unwrap();
        fs::create_dir_all(target.join("data").join("7952987A")).unwrap();

        fs::write(target.join("bin").join("larp.exe"), b"old-larp").unwrap();
        fs::write(target.join("legend-launcher.json"), b"user-config").unwrap();
        fs::write(target.join("data").join("7952987A").join("settings.ini"), b"user-ini").unwrap();

        fs::write(stage.join("bin").join("larp.exe"), b"new-larp").unwrap();
        fs::write(stage.join("legend-launcher.json"), b"must-ignore").unwrap();
        fs::write(stage.join("data").join("7952987A").join("settings.ini"), b"must-ignore").unwrap();

        let copied = copy_staged_tree_safely(&stage, &target).unwrap();
        assert_eq!(copied, 1);
        assert_eq!(fs::read(target.join("bin").join("larp.exe")).unwrap(), b"new-larp");
        assert_eq!(fs::read(target.join("legend-launcher.json")).unwrap(), b"user-config");
        assert_eq!(
            fs::read(target.join("data").join("7952987A").join("settings.ini")).unwrap(),
            b"user-ini"
        );
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn handles_utf8_bom_checksums_nested_zip_root_and_github_host_allowlist() {
        // UTF-8 BOM on line 1 (PowerShell default on Windows) must still parse cleanly.
        let payload = b"legend-v020";
        let good = sha256_hex(payload);
        let bom_sums = format!("\u{FEFF}{good}  Legend-v0.2.0-win64.zip\r\n");
        assert_eq!(
            parse_sha256_for_asset(&bom_sums, "Legend-v0.2.0-win64.zip").as_deref(),
            Some(good.as_str())
        );

        // GitHub host allowlist accepts GitHub & CDN hosts, rejects arbitrary third-party URLs.
        assert!(validate_github_https_url("https://github.com/fixafail/Legend/releases/download/v0.2.0/a.zip").is_ok());
        assert!(validate_github_https_url("https://objects.githubusercontent.com/github-production-release-asset/a.zip").is_ok());
        assert!(validate_github_https_url("https://evil.example.com/a.zip").is_err());

        // Single top-level wrapper folder inside release ZIP is stripped automatically,
        // while protected user paths inside it remain blocked.
        let wrapped_zip = make_test_zip(&[
            ("Legend-v0.2.0-win64/legend-launcher.exe", b"new-launcher"),
            ("Legend-v0.2.0-win64/D3D12/D3D12Core.dll", b"agility"),
            ("Legend-v0.2.0-win64/data/7952987A/settings.ini", b"must-not-extract"),
            ("Legend-v0.2.0-win64/legend-launcher.json", b"must-not-extract"),
        ]);
        let stage = std::env::temp_dir().join(format!("legend-wrapped-zip-{}", std::process::id()));
        let extracted = extract_verified_zip(&wrapped_zip, &stage).unwrap();
        assert_eq!(extracted, 2);
        assert!(stage.join("legend-launcher.exe").is_file());
        assert!(stage.join("D3D12").join("D3D12Core.dll").is_file());
        assert!(!stage.join("Legend-v0.2.0-win64").exists());
        assert!(!stage.join("data").exists());
        assert!(!stage.join("legend-launcher.json").exists());
        assert!(find_staged_launcher(&stage).is_some());

        // Temp path preserves full extension so sibling files (README.md / README.txt) never collide.
        let p1 = temp_update_path(Path::new("README.md"));
        let p2 = temp_update_path(Path::new("README.txt"));
        assert_ne!(p1, p2);

        let _ = fs::remove_dir_all(&stage);
    }

    #[test]
    fn a_request_that_was_not_sent_in_time_is_made_once_more() {
        let run = |answers: &[Result<u32, u32>]| {
            let mut asked = 0;
            let got = once_more_if_not_sent(|| {
                asked += 1;
                match answers[asked - 1] {
                    Ok(v) => Ok(v),
                    Err(12002) => Err(NotSentInTime(12002).into()),
                    Err(code) => bail!("WinHttpSendRequest failed (err {code})"),
                }
            });
            (got.map_err(|e| format!("{e:#}")), asked)
        };
        assert_eq!(run(&[Ok(1)]), (Ok(1), 1));
        assert_eq!(run(&[Err(12002), Ok(2)]), (Ok(2), 2));
        // Never a third time, and the reason stays the one the player can look up.
        assert_eq!(run(&[Err(12002), Err(12002)]), (Err("WinHttpSendRequest failed (err 12002)".to_owned()), 2));
        assert_eq!(run(&[Err(12029), Ok(3)]), (Err("WinHttpSendRequest failed (err 12029)".to_owned()), 1));
    }

    #[test]
    #[ignore = "requires live HTTPS internet access to GitHub"]
    fn live_winhttp_checks_github_releases_and_cdn_redirect() {
        // 1. Live GitHub API check against fixafail/Legend (currently 404 NoReleasePublished
        //    or 200 UpToDate/UpdateAvailable — proves TLS + WinHTTP + API headers work).
        let state = check_latest_release();
        assert!(
            matches!(
                state,
                UpdateCheckState::NoReleasePublished
                    | UpdateCheckState::UpToDate { .. }
                    | UpdateCheckState::UpdateAvailable(_)
            ),
            "unexpected WinHTTP GitHub check state: {state:?}"
        );

        // 2. Live HTTPS download of a small binary/raw asset via non-API headers (proves
        //    redirect & raw content download path without GitHub JSON Accept header).
        let resp = winhttp_get_bytes(
            "https://raw.githubusercontent.com/fixafail/Legend/main/LICENSE",
            5_000,
            10_000,
            false,
            None,
        )
        .expect("WinHTTP raw download failed");
        assert_eq!(resp.status, 200);
        assert!(resp.body.len() > 10_000, "LICENSE unexpectedly short: {}", resp.body.len());
    }
}
