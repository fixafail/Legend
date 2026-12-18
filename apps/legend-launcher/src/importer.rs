// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Fail-safe importer for saves, `settings.ini` and `controls.ini` from another
//! Legend- or larp-compatible installation.
//!
//! Safety rules (each one has a unit test below):
//! - The source is strictly read-only: files are opened for reading only, never
//!   moved, renamed or deleted.
//! - A scan ([`scan_source`]) shows exactly what was found before anything is
//!   written; every item can be deselected.
//! - Every existing file an import would overwrite is first copied to
//!   `<data>/backups/import-<UTC timestamp>/`, and every copy is compared
//!   byte for byte with its original ([`verify_copy`]) before the first byte
//!   of the destination changes. A failed or differing backup aborts the
//!   import. The backup folder alone restores what was replaced (its
//!   `import-manifest.txt` names where each part came from).
//! - An imported `settings.ini` is never copied verbatim: only keys the runtime
//!   knows (`larp_game::settings::SETTINGS`, the "picture" page, plus the
//!   launcher's audio layer keys) with values the runtime accepts are taken,
//!   machine-specific keys and paths are dropped (the same policy as the F10
//!   menu's settings share), and the result goes through
//!   [`sanitize_for_stability`] for this machine's GPU.
//! - Saves are merged file by file (nothing in the destination is deleted);
//!   symlinks and junctions are skipped, so a copy never leaves the source tree.
//! - Self-import (the source is this installation's own data) and any
//!   destination inside the read-only game folder are refused.

use std::fs::{self, File};
use std::io::{self, Read, Write};
use std::path::{Component, Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use anyhow::{Context, Result, bail, ensure};

use crate::config::LauncherConfig;
use crate::settings_ini::{
    AUDIO_BUFFER_CHOICES, AUDIO_REVERB_CHOICES, GraphicsSettings, IniSection, SettingsIniFile,
    frame_generation_factor, sanitize_for_stability,
};
use crate::system_probe::{HardwareProbe, format_bytes, paths_overlap};

/// A larger `settings.ini` / `controls.ini` is not one.
const MAX_INI_BYTES: u64 = 1 << 20;
/// Guards against picking a folder whose `saves` is not a title's saves.
const MAX_SAVE_FILES: u64 = 50_000;
const MAX_SAVE_BYTES: u64 = 8 << 30;

/// What an import item is.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ImportKind {
    Saves,
    SettingsIni,
    ControlsIni,
}

impl ImportKind {
    pub const fn label(self) -> &'static str {
        match self {
            Self::Saves => "Savegames (saves\\)",
            Self::SettingsIni => "settings.ini (sanitized)",
            Self::ControlsIni => "controls.ini (key bindings)",
        }
    }

    /// Relative path inside a backup folder.
    const fn backup_name(self) -> &'static str {
        match self {
            Self::Saves => "saves",
            Self::SettingsIni => "settings.ini",
            Self::ControlsIni => "controls.ini",
        }
    }
}

/// One thing found in the source, with where it would go.
#[derive(Debug, Clone)]
pub struct ImportItem {
    pub kind: ImportKind,
    pub source: PathBuf,
    pub target: PathBuf,
    pub files: u64,
    pub bytes: u64,
    /// Something already exists at `target` (it is backed up first).
    pub target_exists: bool,
    pub selected: bool,
}

impl ImportItem {
    pub fn summary(&self) -> String {
        format!(
            "{} file(s) · {}{}",
            self.files,
            format_bytes(self.bytes),
            if self.target_exists { " · existing copy is backed up first" } else { "" }
        )
    }
}

/// This installation's destinations.
#[derive(Debug, Clone)]
pub struct ImportTargets {
    /// `<data>/<TitleId>` (holds `settings.ini` and `saves`).
    pub title_dir: PathBuf,
    /// Where the runtime saves `controls.ini`.
    pub controls_ini: PathBuf,
    /// `<data>/backups`.
    pub backups_root: PathBuf,
    /// Folders nothing may ever be written into (the read-only game folder).
    pub protected: Vec<PathBuf>,
}

impl ImportTargets {
    pub fn for_config(cfg: &LauncherConfig) -> Self {
        let settings = cfg.resolved_settings_ini();
        let title_dir = settings
            .parent()
            .map_or_else(|| cfg.resolved_data_dir(), Path::to_path_buf);
        let protected = cfg
            .valid_game_exe()
            .and_then(|exe| exe.parent().map(Path::to_path_buf))
            .into_iter()
            .collect();
        Self {
            title_dir,
            controls_ini: cfg.resolved_controls_ini(),
            backups_root: cfg.resolved_data_dir().join("backups"),
            protected,
        }
    }
}

/// What a scan found (shown to the user before anything is written).
#[derive(Debug, Clone)]
pub struct ImportPlan {
    pub source_root: PathBuf,
    pub source_title_dir: Option<PathBuf>,
    pub items: Vec<ImportItem>,
}

impl ImportPlan {
    pub fn any_selected(&self) -> bool {
        self.items.iter().any(|i| i.selected)
    }
}

/// What an import did.
#[derive(Debug, Clone, Default)]
pub struct ImportReport {
    /// The verified backup of everything that was replaced (`None` when nothing
    /// existed yet).
    pub backup_dir: Option<PathBuf>,
    pub backed_up_files: u64,
    pub imported: Vec<String>,
    /// Settings keys left out, and the Stability Guard's repairs.
    pub notes: Vec<String>,
}

/// Finds saves, `settings.ini` and `controls.ini` under `picked`: the folder of
/// another installation (`<root>/data/<TitleId>`), its data folder
/// (`<data>/<TitleId>`), or the title folder itself. Reads directory listings
/// and file sizes only.
pub fn scan_source(picked: &Path, title_id: &str, targets: &ImportTargets) -> Result<ImportPlan> {
    ensure!(picked.is_dir(), "not a folder: {}", picked.display());
    let picked = picked.canonicalize().unwrap_or_else(|_| picked.to_path_buf());

    let has_title_data = |dir: &Path| dir.join("settings.ini").is_file() || dir.join("saves").is_dir();
    let title_dir = [picked.clone(), picked.join(title_id), picked.join("data").join(title_id)]
        .into_iter()
        .find(|dir| dir.is_dir() && has_title_data(dir));

    if let Some(dir) = &title_dir
        && paths_overlap(dir, &targets.title_dir)
    {
        bail!(
            "{} is this installation's own data folder — choose another Legend/larp installation",
            dir.display()
        );
    }
    if paths_overlap(&picked, &targets.title_dir) && title_dir.is_none() {
        bail!("{} is inside this installation's own data folder", picked.display());
    }

    let mut items = Vec::new();
    if let Some(dir) = &title_dir {
        let saves = dir.join("saves");
        if saves.is_dir() {
            let listing = list_files(&saves)?;
            if !listing.files.is_empty() {
                let target = targets.title_dir.join("saves");
                items.push(ImportItem {
                    kind: ImportKind::Saves,
                    target_exists: target.is_dir() && !list_files(&target)?.files.is_empty(),
                    source: saves,
                    target,
                    files: listing.files.len() as u64,
                    bytes: listing.bytes,
                    selected: true,
                });
            }
        }
        if let Some(len) = small_file_len(&dir.join("settings.ini")) {
            let target = targets.title_dir.join("settings.ini");
            items.push(ImportItem {
                kind: ImportKind::SettingsIni,
                source: dir.join("settings.ini"),
                target_exists: target.is_file(),
                target,
                files: 1,
                bytes: len,
                selected: true,
            });
        }
    }

    // In the runtime's own order (`larp-hle`'s mouse module): where there is
    // more than one, the first is the one the player's keys came from.
    let mut controls_candidates = vec![picked.join("controls.ini")];
    if let Some(dir) = &title_dir {
        controls_candidates.push(dir.join("controls.ini"));
    }
    controls_candidates.push(picked.join("bin").join("controls.ini"));
    if let Some(src) = controls_candidates
        .into_iter()
        .find(|p| small_file_len(p).is_some() && !paths_overlap(p, &targets.controls_ini))
    {
        items.push(ImportItem {
            kind: ImportKind::ControlsIni,
            bytes: small_file_len(&src).unwrap_or(0),
            source: src,
            target_exists: targets.controls_ini.is_file(),
            target: targets.controls_ini.clone(),
            files: 1,
            selected: true,
        });
    }

    ensure!(
        !items.is_empty(),
        "no Legend/larp-compatible saves, settings.ini or controls.ini found in {} \
         (expected data\\{title_id}\\ or {title_id}\\ with settings.ini or saves\\)",
        picked.display()
    );
    for item in &items {
        refuse_protected(&item.target, targets)?;
    }
    Ok(ImportPlan { source_root: picked, source_title_dir: title_dir, items })
}

/// Backs up, then imports every selected item of `plan`.
pub fn apply_import(
    plan: &ImportPlan,
    targets: &ImportTargets,
    hw: &HardwareProbe,
    cfg: &LauncherConfig,
) -> Result<ImportReport> {
    let selected: Vec<&ImportItem> = plan.items.iter().filter(|i| i.selected).collect();
    ensure!(!selected.is_empty(), "nothing selected to import");
    for item in &selected {
        ensure!(item.source.exists(), "source vanished: {}", item.source.display());
        ensure!(
            !paths_overlap(&item.source, &item.target),
            "refusing to import {} onto itself",
            item.source.display()
        );
        refuse_protected(&item.target, targets)?;
    }

    // 1. Verified backup of everything that would be replaced, before any write.
    let mut report = ImportReport::default();
    let replacing: Vec<&&ImportItem> = selected.iter().filter(|i| i.target.exists()).collect();
    if !replacing.is_empty() {
        let backup_dir = unique_backup_dir(&targets.backups_root)?;
        refuse_protected(&backup_dir, targets)?;
        fs::create_dir_all(&backup_dir).with_context(|| format!("creating {}", backup_dir.display()))?;
        let mut manifest = format!(
            "Legend import backup\ncreated_utc = {}\nsource = {}\n",
            utc_stamp(SystemTime::now()),
            plan.source_root.display()
        );
        for item in replacing {
            let dest = backup_dir.join(item.kind.backup_name());
            let copied = if item.target.is_dir() {
                let listing = list_files(&item.target)?;
                copy_listed(&item.target, &dest, &listing)?;
                ensure!(
                    list_files(&dest)?.files == listing.files,
                    "backup of {} could not be verified (its files differ) — import aborted, nothing was changed",
                    item.target.display()
                );
                for rel in &listing.files {
                    verify_copy(&safe_join(&item.target, rel)?, &safe_join(&dest, rel)?)?;
                }
                listing.files.len() as u64
            } else {
                copy_file_atomic(&item.target, &dest)?;
                verify_copy(&item.target, &dest)?;
                1
            };
            report.backed_up_files += copied;
            manifest.push_str(&format!("backed_up = {} <- {}\n", item.kind.backup_name(), item.target.display()));
        }
        fs::write(backup_dir.join("import-manifest.txt"), manifest)
            .with_context(|| format!("writing manifest in {}", backup_dir.display()))?;
        report.backup_dir = Some(backup_dir);
    }

    // 2. Import (the source is only ever read).
    for item in selected {
        match item.kind {
            ImportKind::Saves => {
                let listing = list_files(&item.source)?;
                copy_listed(&item.source, &item.target, &listing)?;
                report.imported.push(format!(
                    "{} save file(s) ({})",
                    listing.files.len(),
                    format_bytes(listing.bytes)
                ));
            }
            ImportKind::SettingsIni => {
                let theirs = read_small_text(&item.source)?;
                let ours = SettingsIniFile::load_or_default(&item.target)?;
                let merged = merge_imported_settings(&ours, &theirs, hw, cfg);
                merged.ini.save(&item.target)?;
                report.imported.push(format!("settings.ini ({} setting(s))", merged.imported.len()));
                report.notes.extend(merged.skipped.into_iter().map(|s| format!("skipped {s}")));
                report.notes.extend(merged.repairs.into_iter().map(|r| format!("Stability Guard: {r}")));
            }
            ImportKind::ControlsIni => {
                ensure!(
                    small_file_len(&item.source).is_some(),
                    "{} is not a controls.ini (missing or larger than 1 MiB)",
                    item.source.display()
                );
                copy_file_atomic(&item.source, &item.target)?;
                report.imported.push("controls.ini".to_owned());
            }
        }
    }
    Ok(report)
}

/// The outcome of merging a foreign `settings.ini` into ours.
#[derive(Debug, Clone)]
pub struct SettingsMerge {
    pub ini: SettingsIniFile,
    /// `key = value` taken over.
    pub imported: Vec<String>,
    /// Keys left out, with why.
    pub skipped: Vec<String>,
    /// What [`sanitize_for_stability`] repaired for this machine.
    pub repairs: Vec<String>,
}

/// Merges the valid, machine-independent settings of `theirs` into `ours`
/// (keeping every comment and unrelated key of ours), then runs the Stability
/// Guard for this machine.
pub fn merge_imported_settings(
    ours: &SettingsIniFile,
    theirs: &str,
    hw: &HardwareProbe,
    cfg: &LauncherConfig,
) -> SettingsMerge {
    let theirs = SettingsIniFile::parse(theirs);
    let mut ini = ours.clone();
    let mut imported = Vec::new();
    let mut skipped = Vec::new();

    for (key, value) in theirs.entries() {
        let lower = key.to_ascii_lowercase();
        let layer_choices = match lower.as_str() {
            "audio_buffer" => Some(AUDIO_BUFFER_CHOICES),
            "audio_reverb" => Some(AUDIO_REVERB_CHOICES),
            _ => None,
        };
        if lower == "keep_graphics_pipelines" {
            skipped.push(format!("{key} (managed by the Stability Guard)"));
            continue;
        }
        if machine_specific(&lower) || looks_like_path(&value) {
            skipped.push(format!("{key} (machine-specific)"));
            continue;
        }
        if let Some(choices) = layer_choices {
            match choices.iter().find(|(c, _)| c.eq_ignore_ascii_case(value.trim())) {
                Some((c, _)) => {
                    ini.set(&lower, c, IniSection::Layer);
                    imported.push(format!("{lower} = {c}"));
                }
                None => skipped.push(format!("{key} (value {value:?} not accepted)")),
            }
            continue;
        }
        let Some(setting) = larp_game::settings::SETTINGS.iter().find(|s| s.key.eq_ignore_ascii_case(&lower)) else {
            skipped.push(format!("{key} (unknown key)"));
            continue;
        };
        if setting.page != larp_game::settings::Page::Picture {
            skipped.push(format!("{key} (experimental [untested] option)"));
            continue;
        }
        let v = value.trim();
        let canonical = if v.eq_ignore_ascii_case("default") {
            Some("default")
        } else {
            setting.choices.iter().find(|c| c.text.eq_ignore_ascii_case(v)).map(|c| c.text)
        };
        match canonical {
            Some(c) => {
                ini.set(setting.key, c, IniSection::Picture);
                imported.push(format!("{} = {c}", setting.key));
            }
            None => skipped.push(format!("{key} (value {value:?} not accepted)")),
        }
    }

    let mut gfx = GraphicsSettings::from_ini(&ini);
    let mut cfg = cfg.clone();
    let repairs = sanitize_for_stability(hw, &mut cfg, &mut gfx);
    gfx.apply_to_ini(&mut ini);
    SettingsMerge { ini, imported, skipped, repairs }
}

/// What cleaning the local `settings.ini` did.
#[derive(Debug, Clone, Default)]
pub struct SettingsCleanupReport {
    /// Verified backup folder created before modifying `settings.ini` (`None`
    /// only if no file existed yet on disk).
    pub backup_dir: Option<PathBuf>,
    /// Valid `[picture]` and `[layer]` settings preserved.
    pub kept: Vec<String>,
    /// Unknown foreign keys dropped.
    pub removed_unknown: Vec<String>,
    /// Non-default `[untested]` overrides reset to title defaults.
    pub removed_untested: Vec<String>,
    /// Invalid values reset or Stability Guard repairs applied for this GPU.
    pub repairs: Vec<String>,
}

/// Builds a clean `settings.ini` from `current`: keeps every valid Legend
/// `[picture]` and `[layer]` setting (preserving local `pipeline_cache_dir`
/// when outside the read-only game folder), removes foreign unknown keys and
/// `[untested]` overrides, and runs the Stability Guard for `hw`.
pub fn build_cleaned_settings_ini(
    current: &SettingsIniFile,
    hw: &HardwareProbe,
    cfg: &mut LauncherConfig,
    protected_dirs: &[PathBuf],
) -> (SettingsIniFile, SettingsCleanupReport) {
    use larp_game::settings::{Page, SETTINGS, renamed_key};

    let mut clean = SettingsIniFile::default();
    let mut report = SettingsCleanupReport::default();

    for (key, value) in current.entries() {
        let lower = key.to_ascii_lowercase();
        let v = value.trim();

        match lower.as_str() {
            "audio_buffer" => {
                if v.eq_ignore_ascii_case("default") || v.is_empty() {
                    continue;
                }
                if let Some((canonical, _)) = AUDIO_BUFFER_CHOICES
                    .iter()
                    .find(|(c, _)| c.eq_ignore_ascii_case(v))
                {
                    clean.set("audio_buffer", canonical, IniSection::Layer);
                    report.kept.push(format!("audio_buffer = {canonical}"));
                } else {
                    report.repairs.push(format!("audio_buffer = {v:?} reset to default"));
                }
                continue;
            }
            "audio_reverb" => {
                if v.eq_ignore_ascii_case("default") || v.is_empty() {
                    continue;
                }
                if let Some((canonical, _)) = AUDIO_REVERB_CHOICES
                    .iter()
                    .find(|(c, _)| c.eq_ignore_ascii_case(v))
                {
                    clean.set("audio_reverb", canonical, IniSection::Layer);
                    report.kept.push(format!("audio_reverb = {canonical}"));
                } else {
                    report.repairs.push(format!("audio_reverb = {v:?} reset to default"));
                }
                continue;
            }
            "keep_graphics_pipelines" => {
                if v.eq_ignore_ascii_case("off") {
                    clean.set("keep_graphics_pipelines", "off", IniSection::Layer);
                    report.kept.push("keep_graphics_pipelines = off".to_owned());
                } else if !v.is_empty() && !v.eq_ignore_ascii_case("default") {
                    clean.set("keep_graphics_pipelines", "off", IniSection::Layer);
                    report.repairs.push(
                        "keep_graphics_pipelines locked Off (prevents commit crashes)".to_owned(),
                    );
                }
                continue;
            }
            "pipeline_cache_dir" => {
                let unquoted = v.trim_matches('"').trim();
                if unquoted.is_empty() || unquoted.eq_ignore_ascii_case("default") {
                    continue;
                }
                let overlaps_protected = protected_dirs
                    .iter()
                    .any(|dir| paths_overlap(Path::new(unquoted), dir));
                if overlaps_protected {
                    report.repairs.push(
                        "pipeline_cache_dir pointed inside read-only game folder; reset to default"
                            .to_owned(),
                    );
                } else {
                    clean.set("pipeline_cache_dir", unquoted, IniSection::Layer);
                    report.kept.push(format!("pipeline_cache_dir = {unquoted}"));
                }
                continue;
            }
            _ => {}
        }

        let canonical_key = renamed_key(&lower).unwrap_or(lower.as_str());
        let Some(setting) = SETTINGS
            .iter()
            .find(|s| s.key.eq_ignore_ascii_case(canonical_key))
        else {
            report.removed_unknown.push(format!("{key} = {v}"));
            continue;
        };

        if setting.page != Page::Picture {
            if !v.is_empty() && !v.eq_ignore_ascii_case("default") {
                report.removed_untested.push(format!("{} = {v}", setting.key));
            }
            continue;
        }

        if v.is_empty() || v.eq_ignore_ascii_case("default") {
            continue;
        }

        if setting.key == "frame_generation" {
            let fg_lower = v.to_ascii_lowercase();
            if fg_lower == "off" || frame_generation_factor(&fg_lower).is_some() {
                clean.set("frame_generation", &fg_lower, IniSection::Picture);
                report.kept.push(format!("frame_generation = {fg_lower}"));
            } else {
                report
                    .repairs
                    .push(format!("frame_generation = {v:?} reset to default"));
            }
            continue;
        }

        if let Some(choice) = setting
            .choices
            .iter()
            .find(|c| c.text.eq_ignore_ascii_case(v))
        {
            clean.set(setting.key, choice.text, IniSection::Picture);
            report.kept.push(format!("{} = {}", setting.key, choice.text));
        } else {
            report
                .repairs
                .push(format!("{} = {v:?} reset to default", setting.key));
        }
    }

    let mut gfx = GraphicsSettings::from_ini(&clean);
    if hw.gpu_warning.is_none() {
        report.repairs.extend(sanitize_for_stability(hw, cfg, &mut gfx));
    }
    gfx.apply_to_ini(&mut clean);
    (clean, report)
}

/// Backs up `ini_path` (with byte-for-byte verification) into
/// `<backups_root>/settings-cleanup-<UTC>/` and atomically writes the cleaned
/// `settings.ini`. Refuses to touch anything inside the read-only game folder.
pub fn clean_settings_ini_with_backup(
    ini_path: &Path,
    targets: &ImportTargets,
    hw: &HardwareProbe,
    cfg: &mut LauncherConfig,
) -> Result<(SettingsIniFile, SettingsCleanupReport)> {
    refuse_protected(ini_path, targets)?;

    let (current, had_file) = if ini_path.exists() {
        let text = read_small_text(ini_path)?;
        (SettingsIniFile::parse(&text), true)
    } else {
        (SettingsIniFile::default(), false)
    };

    let backup_dir = if had_file {
        let dir = unique_backup_dir_with_prefix(&targets.backups_root, "settings-cleanup")?;
        refuse_protected(&dir, targets)?;
        fs::create_dir_all(&dir).with_context(|| format!("creating {}", dir.display()))?;
        let dest = dir.join("settings.ini");
        copy_file_atomic(ini_path, &dest)?;
        verify_copy(ini_path, &dest)?;
        Some(dir)
    } else {
        None
    };

    let (cleaned, mut report) =
        build_cleaned_settings_ini(&current, hw, cfg, &targets.protected);

    if let Some(dir) = &backup_dir {
        let mut manifest = format!(
            "Legend settings.ini cleanup backup\ncreated_utc = {}\nsource = {}\n",
            utc_stamp(SystemTime::now()),
            ini_path.display()
        );
        for item in &report.kept {
            manifest.push_str(&format!("kept = {item}\n"));
        }
        for item in &report.removed_unknown {
            manifest.push_str(&format!("removed_unknown = {item}\n"));
        }
        for item in &report.removed_untested {
            manifest.push_str(&format!("removed_untested = {item}\n"));
        }
        for item in &report.repairs {
            manifest.push_str(&format!("repair = {item}\n"));
        }
        fs::write(dir.join("cleanup-manifest.txt"), manifest)
            .with_context(|| format!("writing manifest in {}", dir.display()))?;
    }

    cleaned.save(ini_path)?;
    report.backup_dir = backup_dir;
    Ok((cleaned, report))
}

/// Machine-specific keys (the F10 menu's settings share leaves the same out):
/// folders, paths, libraries, devices and memory budgets.
fn machine_specific(key: &str) -> bool {
    matches!(key, "pipeline_cache_dir" | "stream_budget" | "card_budget")
        || key.ends_with("_dir")
        || key.ends_with("_id")
        || ["path", "folder", "dll", "device", "guid", "serial"].iter().any(|w| key.contains(w))
}

/// A drive, UNC path or slash.
fn looks_like_path(value: &str) -> bool {
    value.contains(":\\")
        || value.contains(":/")
        || value.starts_with("\\\\")
        || value.starts_with('/')
        || value.contains('\\')
}

pub(crate) fn refuse_protected(target: &Path, targets: &ImportTargets) -> Result<()> {
    // On Windows an existing path canonicalizes with a verbatim prefix,
    // a new file does not. Resolve the nearest existing parent on both sides.
    let resolve = |path: &Path| -> Result<PathBuf> {
        let path = std::path::absolute(path)?;
        for ancestor in path.ancestors() {
            if ancestor.try_exists()? {
                let suffix = path.strip_prefix(ancestor)?;
                let base = ancestor.canonicalize()?;
                return Ok(if suffix.as_os_str().is_empty() { base } else { base.join(suffix) });
            }
        }
        bail!("cannot resolve destination {}", path.display())
    };
    let resolved = resolve(target)?;
    for dir in &targets.protected {
        ensure!(
            !paths_overlap(&resolved, &resolve(dir)?),
            "refusing to write {} inside the read-only game folder",
            target.display()
        );
    }
    Ok(())
}

fn small_file_len(path: &Path) -> Option<u64> {
    let meta = fs::metadata(path).ok()?;
    (meta.is_file() && meta.len() <= MAX_INI_BYTES).then_some(meta.len())
}

fn read_small_text(path: &Path) -> Result<String> {
    let len = small_file_len(path)
        .with_context(|| format!("{} is missing or larger than 1 MiB", path.display()))?;
    let bytes = fs::read(path).with_context(|| format!("reading {}", path.display()))?;
    ensure!(bytes.len() as u64 == len, "{} changed while reading", path.display());
    Ok(SettingsIniFile::decode_bytes(&bytes))
}

/// Regular files under a folder (relative paths), never following symlinks or
/// junctions.
#[derive(Debug, Default)]
struct Listing {
    files: Vec<PathBuf>,
    bytes: u64,
}

fn list_files(root: &Path) -> Result<Listing> {
    let mut out = Listing::default();
    let mut stack = vec![root.to_path_buf()];
    while let Some(dir) = stack.pop() {
        for entry in fs::read_dir(&dir).with_context(|| format!("reading {}", dir.display()))? {
            let entry = entry?;
            let file_type = entry.file_type()?;
            if file_type.is_symlink() {
                continue;
            }
            let path = entry.path();
            if file_type.is_dir() {
                stack.push(path);
            } else if file_type.is_file() {
                let rel = path.strip_prefix(root).context("listing escaped its root")?.to_path_buf();
                out.bytes = out.bytes.saturating_add(entry.metadata()?.len());
                out.files.push(rel);
                ensure!(
                    out.files.len() as u64 <= MAX_SAVE_FILES && out.bytes <= MAX_SAVE_BYTES,
                    "{} holds more than {MAX_SAVE_FILES} files or {} — not a title's saves",
                    root.display(),
                    format_bytes(MAX_SAVE_BYTES)
                );
            }
        }
    }
    out.files.sort();
    Ok(out)
}

/// Fails unless `copy` holds exactly the bytes of `original` (both read
/// again from disk): the check of every backed-up file before an import
/// writes anything.
fn verify_copy(original: &Path, copy: &Path) -> Result<()> {
    ensure!(
        same_bytes(original, copy)?,
        "backup of {} differs from the original — import aborted, nothing was changed",
        original.display()
    );
    Ok(())
}

/// Whether two files hold the same bytes, compared in 64 KiB blocks.
fn same_bytes(a: &Path, b: &Path) -> Result<bool> {
    let open = |p: &Path| File::open(p).with_context(|| format!("reading {}", p.display()));
    let (mut fa, mut fb) = (open(a)?, open(b)?);
    if fa.metadata()?.len() != fb.metadata()?.len() {
        return Ok(false);
    }
    let (mut ba, mut bb) = (vec![0u8; 64 << 10], vec![0u8; 64 << 10]);
    loop {
        let (n, m) = (read_full(&mut fa, &mut ba)?, read_full(&mut fb, &mut bb)?);
        if n != m || ba[..n] != bb[..m] {
            return Ok(false);
        }
        if n == 0 {
            return Ok(true);
        }
    }
}

/// Reads until `buf` is full or the file ends; the bytes read.
fn read_full(file: &mut File, buf: &mut [u8]) -> io::Result<usize> {
    let mut filled = 0;
    while filled < buf.len() {
        match file.read(&mut buf[filled..]) {
            Ok(0) => break,
            Ok(n) => filled += n,
            Err(e) if e.kind() == io::ErrorKind::Interrupted => {}
            Err(e) => return Err(e),
        }
    }
    Ok(filled)
}

/// `base` joined with `rel`, refusing anything but plain names (no `..`, no
/// root, no drive), so a copy can never leave `base`.
fn safe_join(base: &Path, rel: &Path) -> Result<PathBuf> {
    ensure!(
        rel.components().all(|c| matches!(c, Component::Normal(_))),
        "refusing unsafe relative path {}",
        rel.display()
    );
    Ok(base.join(rel))
}

fn copy_listed(src_root: &Path, dst_root: &Path, listing: &Listing) -> Result<()> {
    for rel in &listing.files {
        let from = safe_join(src_root, rel)?;
        let to = safe_join(dst_root, rel)?;
        copy_file_atomic(&from, &to)?;
    }
    Ok(())
}

/// Streams `from` (opened read-only) into a temporary sibling of `to`, flushes
/// it, then renames it over `to`, so a destination is never half written.
fn copy_file_atomic(from: &Path, to: &Path) -> Result<()> {
    if let Some(parent) = to.parent() {
        fs::create_dir_all(parent).with_context(|| format!("creating {}", parent.display()))?;
    }
    let name = to.file_name().context("destination has no file name")?;
    let tmp = to.with_file_name(format!("{}.legend-import.tmp", name.to_string_lossy()));
    let result = (|| -> Result<()> {
        let mut reader = File::open(from).with_context(|| format!("reading {}", from.display()))?;
        let mut writer = File::create(&tmp).with_context(|| format!("writing {}", tmp.display()))?;
        io::copy(&mut reader, &mut writer).with_context(|| format!("copying {}", from.display()))?;
        writer.flush()?;
        writer.sync_all()?;
        drop(writer);
        fs::rename(&tmp, to).with_context(|| format!("replacing {}", to.display()))?;
        Ok(())
    })();
    if result.is_err() {
        let _ = fs::remove_file(&tmp);
    }
    result
}

/// `<backups_root>/import-YYYYMMDD-HHMMSS` (UTC), suffixed when taken.
fn unique_backup_dir(backups_root: &Path) -> Result<PathBuf> {
    unique_backup_dir_with_prefix(backups_root, "import")
}

/// `<backups_root>/<prefix>-YYYYMMDD-HHMMSS` (UTC), suffixed when taken.
fn unique_backup_dir_with_prefix(backups_root: &Path, prefix: &str) -> Result<PathBuf> {
    let stamp = utc_stamp(SystemTime::now());
    let base = backups_root.join(format!("{prefix}-{stamp}"));
    if !base.exists() {
        return Ok(base);
    }
    for n in 2..1000 {
        let candidate = backups_root.join(format!("{prefix}-{stamp}-{n}"));
        if !candidate.exists() {
            return Ok(candidate);
        }
    }
    bail!("no free backup folder name under {}", backups_root.display())
}

/// `YYYYMMDD-HHMMSS` in UTC.
fn utc_stamp(at: SystemTime) -> String {
    let secs = at.duration_since(UNIX_EPOCH).map_or(0, |d| d.as_secs());
    let (days, rem) = (secs / 86_400, secs % 86_400);
    let (y, m, d) = civil_from_days(days as i64);
    format!("{y:04}{m:02}{d:02}-{:02}{:02}{:02}", rem / 3600, (rem % 3600) / 60, rem % 60)
}

/// Days since 1970-01-01 to a proleptic Gregorian date (Howard Hinnant's algorithm).
fn civil_from_days(z: i64) -> (i64, u32, u32) {
    let z = z + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z.rem_euclid(146_097);
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let m = (if mp < 10 { mp + 3 } else { mp - 9 }) as u32;
    (if m <= 2 { y + 1 } else { y }, m, d)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::system_probe::GpuVendor;
    use std::collections::BTreeMap;

    const TITLE: &str = "7952987A";

    /// A scratch tree: `other/` (the source install), `mine/` (this install),
    /// `game/` (the read-only game folder). Removed again on drop.
    struct Fixture {
        base: PathBuf,
        other_root: PathBuf,
        other_title: PathBuf,
        targets: ImportTargets,
    }

    impl Drop for Fixture {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.base);
        }
    }

    fn write(path: &Path, bytes: &[u8]) {
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, bytes).unwrap();
    }

    fn fixture(name: &str) -> Fixture {
        let base = std::env::temp_dir().join(format!("legend-import-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        let other_root = base.join("other");
        let other_title = other_root.join("data").join(TITLE);
        write(&other_title.join("saves/user1/scid/Slot~01/data.bin"), b"their save slot 1");
        write(&other_title.join("saves/user1/scid/Slot~02/data.bin"), b"their save slot 2");
        write(
            &other_title.join("settings.ini"),
            b"[picture]\nlanguage = de\nhud_scale = 75%\n[layer]\naudio_buffer = low\n",
        );
        write(&other_root.join("controls.ini"), b"[keys]\nwalk = Alt\n");

        let mine_title = base.join("mine").join("data").join(TITLE);
        write(&mine_title.join("saves/user1/scid/Slot~01/data.bin"), b"my old slot 1");
        write(&mine_title.join("saves/user1/scid/Slot~09/data.bin"), b"my only slot 9");
        write(&mine_title.join("settings.ini"), b"; mine\n[picture]\nlanguage = en\n");
        write(&base.join("mine").join("controls.ini"), b"[keys]\nwalk = none\n");
        fs::create_dir_all(base.join("game")).unwrap();

        let targets = ImportTargets {
            title_dir: mine_title,
            controls_ini: base.join("mine").join("controls.ini"),
            backups_root: base.join("mine").join("data").join("backups"),
            protected: vec![base.join("game")],
        };
        Fixture { base, other_root, other_title, targets }
    }

    /// Every file under `root` with its bytes.
    fn snapshot(root: &Path) -> BTreeMap<PathBuf, Vec<u8>> {
        let listing = list_files(root).unwrap();
        listing.files.iter().map(|rel| (rel.clone(), fs::read(root.join(rel)).unwrap())).collect()
    }

    fn hw_16gb_nvidia() -> HardwareProbe {
        HardwareProbe {
            gpu_name: "NVIDIA GeForce RTX 4080".to_owned(),
            gpu_vendor: GpuVendor::Nvidia,
            vram_bytes: 16 << 30,
            dlss_present: true,
            ..HardwareProbe::default()
        }
    }

    #[test]
    fn shared_presets_respect_small_card_audit_and_preserve_local_files() {
        use larp_hle::settings::presets;
        use crate::settings_ini::{audit_settings_ini, SettingsIniFile};
        let fx = fixture("preset-guard");
        let settings = fx.targets.title_dir.join("settings.ini");
        let controls = &fx.targets.controls_ini;
        let preset = fx.other_root.join("community.ini");
        let input = b"[legend-settings]\nversion=1\n[settings]\npeople_texture_limit=ultra\ntexture_level_bias=0\nunknown=1\ngamma=bogus\nupscaler=dlss\n[menu]\nconsole=series-x\n[controls]\njump=Space\n";
        write(&preset, input);
        let mut hw = hw_16gb_nvidia();
        for gib in [0, 8, 16] {
            hw.vram_bytes = gib << 30;
            let old = fs::read(&settings).unwrap();
            let report = presets::import_preset(&preset, &settings, controls, hw.vram_bytes).unwrap();
            assert_eq!(report.ignored, 1);
            assert_eq!(report.guarded, if gib < 10 { 3 } else { 0 });
            assert_eq!(report.skipped, report.guarded + 1);
            assert_eq!(fs::read(report.backup.unwrap().join("settings.ini")).unwrap(), old);
            let result = fs::read_to_string(&settings).unwrap();
            assert!(result.contains("upscaler = dlss") && !result.contains("bogus"));
            let audit = audit_settings_ini(&SettingsIniFile::parse(&result), &hw);
            assert!(audit.low_vram_risky_overrides.is_empty());
            assert_eq!(result.contains("people_texture_limit = ultra"), gib == 16);
            assert_eq!(fs::read(&preset).unwrap(), input);
        }
    }

    #[test]
    fn launcher_exports_compatible_controls_without_installation_data() {
        use larp_hle::settings::presets;
        let fx = fixture("preset-export");
        let path = fx.other_root.join("legend.ini");
        let settings = fx.targets.title_dir.join("settings.ini");
        let controls = &fx.targets.controls_ini;
        let ini = SettingsIniFile::parse("[picture]\nupscaler = dlss\n[layer]\npipeline_cache_dir = C:\\Users\\Someone\n");
        presets::export_preset(&path, &settings, controls, &ini.to_text()).unwrap();
        let text = fs::read_to_string(&path).unwrap();
        assert!(text.starts_with("[legend-settings]\nversion = 1"));
        assert!(!text.contains("Someone") && text.contains("[controls]"));
        let report = presets::import_preset(&path, &settings, controls, 8 << 30).unwrap();
        assert!(report.applied >= 2 && report.skipped == 0);
        assert!(refuse_protected(&fx.base.join("game/export.ini"), &fx.targets).is_err());
        assert!(refuse_protected(&fx.base.join("game/nested/export.ini"), &fx.targets).is_err());
        assert!(refuse_protected(&fx.base.join("game-other/export.ini"), &fx.targets).is_ok());
    }

    #[test]
    fn import_backs_up_and_verifies_before_overwriting_and_leaves_the_source_untouched() {
        let fx = fixture("roundtrip");
        let source_before = snapshot(&fx.other_root);
        let mine_before = snapshot(&fx.targets.title_dir);

        let plan = scan_source(&fx.other_root, TITLE, &fx.targets).unwrap();
        let kinds: Vec<ImportKind> = plan.items.iter().map(|i| i.kind).collect();
        assert_eq!(kinds, [ImportKind::Saves, ImportKind::SettingsIni, ImportKind::ControlsIni]);
        assert!(plan.items.iter().all(|i| i.selected && i.target_exists));
        let saves = &plan.items[0];
        assert_eq!((saves.files, saves.bytes), (2, 34));
        assert!(saves.summary().contains("backed up first"), "{}", saves.summary());

        let report = apply_import(&plan, &fx.targets, &hw_16gb_nvidia(), &LauncherConfig::default()).unwrap();

        // The source is byte-for-byte what it was.
        assert_eq!(snapshot(&fx.other_root), source_before);

        // A verified backup of everything replaced, in data/backups/import-<stamp>.
        let backup = report.backup_dir.clone().expect("a backup");
        assert!(backup.starts_with(&fx.targets.backups_root));
        let leaf = backup.file_name().unwrap().to_string_lossy().into_owned();
        assert!(leaf.starts_with("import-") && leaf.len() >= "import-YYYYMMDD-HHMMSS".len(), "{leaf}");
        assert_eq!(snapshot(&backup.join("saves")), {
            let mut m = BTreeMap::new();
            for (k, v) in &mine_before {
                if let Ok(rel) = k.strip_prefix("saves") {
                    m.insert(rel.to_path_buf(), v.clone());
                }
            }
            m
        });
        assert_eq!(fs::read(backup.join("settings.ini")).unwrap(), b"; mine\n[picture]\nlanguage = en\n");
        assert_eq!(fs::read(backup.join("controls.ini")).unwrap(), b"[keys]\nwalk = none\n");
        assert!(fs::read_to_string(backup.join("import-manifest.txt")).unwrap().contains("backed_up = saves"));
        assert_eq!(report.backed_up_files, 2 + 1 + 1);

        // Imported: saves merged (slot 9 kept), settings merged and sanitized, controls copied.
        let saves = fx.targets.title_dir.join("saves/user1/scid");
        assert_eq!(fs::read(saves.join("Slot~01/data.bin")).unwrap(), b"their save slot 1");
        assert_eq!(fs::read(saves.join("Slot~02/data.bin")).unwrap(), b"their save slot 2");
        assert_eq!(fs::read(saves.join("Slot~09/data.bin")).unwrap(), b"my only slot 9");
        let ini = SettingsIniFile::load_or_default(&fx.targets.title_dir.join("settings.ini")).unwrap();
        assert_eq!(ini.get("language").as_deref(), Some("de"));
        assert_eq!(ini.get("hud_scale").as_deref(), Some("75%"));
        assert_eq!(ini.get("audio_buffer").as_deref(), Some("low"));
        assert!(ini.to_text().starts_with("; mine\n"), "our comments stay");
        assert_eq!(fs::read(&fx.targets.controls_ini).unwrap(), b"[keys]\nwalk = Alt\n");
        // No temporary file is left behind.
        assert!(snapshot(&fx.targets.title_dir).keys().all(|k| !k.to_string_lossy().ends_with(".tmp")));

        // A second import gets its own backup folder.
        let again = apply_import(&plan, &fx.targets, &hw_16gb_nvidia(), &LauncherConfig::default()).unwrap();
        assert_ne!(again.backup_dir, Some(backup));
    }

    /// Restores what an import replaced from its backup folder alone: each
    /// `backed_up = <part> <- <where>` line of its manifest puts the part
    /// back where it was (saves as the whole folder they were).
    fn restore_from_backup(backup: &Path) -> Vec<PathBuf> {
        let manifest = fs::read_to_string(backup.join("import-manifest.txt")).unwrap();
        let mut restored = Vec::new();
        for line in manifest.lines() {
            let Some((part, place)) = line.strip_prefix("backed_up = ").and_then(|l| l.split_once(" <- ")) else {
                continue;
            };
            let (from, to) = (backup.join(part), PathBuf::from(place));
            if from.is_dir() {
                fs::remove_dir_all(&to).unwrap();
                copy_listed(&from, &to, &list_files(&from).unwrap()).unwrap();
            } else {
                copy_file_atomic(&from, &to).unwrap();
            }
            restored.push(to);
        }
        restored
    }

    #[test]
    fn the_backup_restores_every_replaced_file_byte_for_byte() {
        let fx = fixture("restore");
        // Content of the same lengths as the import's, other bytes: a check
        // by count and length alone could not tell them apart.
        write(&fx.targets.title_dir.join("saves/user1/scid/Slot~01/data.bin"), b"MY SAVE SLOT 01!!");
        let title_before = snapshot(&fx.targets.title_dir);
        let controls_before = fs::read(&fx.targets.controls_ini).unwrap();

        let plan = scan_source(&fx.other_root, TITLE, &fx.targets).unwrap();
        let report = apply_import(&plan, &fx.targets, &hw_16gb_nvidia(), &LauncherConfig::default()).unwrap();
        assert_ne!(snapshot(&fx.targets.title_dir), title_before, "the import overwrote");
        assert_ne!(fs::read(&fx.targets.controls_ini).unwrap(), controls_before);

        let backup = report.backup_dir.expect("a backup");
        let restored = restore_from_backup(&backup);
        assert_eq!(restored.len(), 3, "saves, settings.ini and controls.ini: {restored:?}");
        assert_eq!(snapshot(&fx.targets.title_dir), title_before, "every byte as before the import");
        assert_eq!(fs::read(&fx.targets.controls_ini).unwrap(), controls_before);
    }

    #[test]
    fn a_backup_is_verified_by_its_bytes_not_only_its_length() {
        let fx = fixture("verify");
        let (a, b, c) = (fx.base.join("a.bin"), fx.base.join("b.bin"), fx.base.join("c.bin"));
        write(&a, &vec![7u8; (64 << 10) + 3]);
        write(&b, &vec![7u8; (64 << 10) + 3]);
        let mut late = vec![7u8; (64 << 10) + 3];
        late[64 << 10] = 8; // differs only in the second block
        write(&c, &late);
        assert!(verify_copy(&a, &b).is_ok());
        let err = verify_copy(&a, &c).unwrap_err().to_string();
        assert!(err.contains("differs from the original"), "{err}");
        write(&c, b"short");
        assert!(verify_copy(&a, &c).is_err());
        assert!(verify_copy(&a, &fx.base.join("missing.bin")).is_err());
    }

    #[test]
    fn only_selected_items_are_imported_and_nothing_needs_no_backup() {
        let fx = fixture("selected");
        fs::remove_dir_all(fx.targets.title_dir.join("saves")).unwrap();
        let mut plan = scan_source(&fx.other_title, TITLE, &fx.targets).unwrap();
        for item in &mut plan.items {
            item.selected = item.kind == ImportKind::Saves;
        }
        assert!(!plan.items[0].target_exists);
        let report = apply_import(&plan, &fx.targets, &hw_16gb_nvidia(), &LauncherConfig::default()).unwrap();
        assert_eq!(report.backup_dir, None, "nothing existed, nothing to back up");
        assert!(!fx.targets.backups_root.exists());
        assert_eq!(
            fs::read(fx.targets.title_dir.join("settings.ini")).unwrap(),
            b"; mine\n[picture]\nlanguage = en\n",
            "deselected settings.ini is untouched"
        );
        assert_eq!(fs::read(&fx.targets.controls_ini).unwrap(), b"[keys]\nwalk = none\n");

        for item in &mut plan.items {
            item.selected = false;
        }
        assert!(!plan.any_selected());
        assert!(apply_import(&plan, &fx.targets, &hw_16gb_nvidia(), &LauncherConfig::default()).is_err());
    }

    #[test]
    fn key_bindings_alone_are_imported_with_a_backup_and_nothing_else_moves() {
        let fx = fixture("controls-only");
        let source_before = snapshot(&fx.other_root);
        let mine_before = snapshot(&fx.targets.title_dir);
        let mut plan = scan_source(&fx.other_root, TITLE, &fx.targets).unwrap();
        for item in &mut plan.items {
            item.selected = item.kind == ImportKind::ControlsIni;
        }
        let report = apply_import(&plan, &fx.targets, &hw_16gb_nvidia(), &LauncherConfig::default()).unwrap();

        assert_eq!(report.imported, ["controls.ini"]);
        assert_eq!(fs::read(&fx.targets.controls_ini).unwrap(), b"[keys]\nwalk = Alt\n");
        let backup = report.backup_dir.expect("the old bindings are kept");
        assert_eq!(fs::read(backup.join("controls.ini")).unwrap(), b"[keys]\nwalk = none\n");
        assert_eq!(snapshot(&fx.targets.title_dir), mine_before, "saves and settings.ini are untouched");
        assert_eq!(snapshot(&fx.other_root), source_before, "the source is only read");
    }

    #[test]
    fn of_several_key_binding_files_the_one_the_runtime_used_is_taken() {
        let fx = fixture("controls-order");
        write(&fx.other_title.join("controls.ini"), b"[keys]\nwalk = C\n");
        write(&fx.other_root.join("bin").join("controls.ini"), b"[keys]\nwalk = X\n");
        let taken = |fx: &Fixture| {
            let plan = scan_source(&fx.other_root, TITLE, &fx.targets).unwrap();
            let item = plan.items.iter().find(|i| i.kind == ImportKind::ControlsIni).unwrap();
            fs::read(&item.source).unwrap()
        };
        assert_eq!(taken(&fx), b"[keys]\nwalk = Alt\n", "beside the installation first");
        fs::remove_file(fx.other_root.join("controls.ini")).unwrap();
        assert_eq!(taken(&fx), b"[keys]\nwalk = C\n", "then its data folder");
        fs::remove_file(fx.other_title.join("controls.ini")).unwrap();
        assert_eq!(taken(&fx), b"[keys]\nwalk = X\n", "then beside larp.exe");
    }

    #[test]
    fn self_import_and_writes_into_the_game_folder_are_refused() {
        let fx = fixture("self");
        let mine_root = fx.targets.title_dir.parent().unwrap().parent().unwrap().to_path_buf();
        let before = snapshot(&mine_root);
        for picked in [
            fx.targets.title_dir.clone(),
            fx.targets.title_dir.parent().unwrap().to_path_buf(),
            mine_root.clone(),
            fx.targets.title_dir.join("saves"),
        ] {
            let err = scan_source(&picked, TITLE, &fx.targets).unwrap_err().to_string();
            assert!(err.contains("own data folder"), "{}: {err}", picked.display());
        }
        assert!(scan_source(&fx.base.join("missing"), TITLE, &fx.targets).is_err());
        assert!(scan_source(&fx.base.join("game"), TITLE, &fx.targets).is_err(), "nothing to import there");

        // A plan whose item points onto its own source is refused at import time.
        let mut plan = scan_source(&fx.other_root, TITLE, &fx.targets).unwrap();
        plan.items[0].target = plan.items[0].source.clone();
        assert!(apply_import(&plan, &fx.targets, &hw_16gb_nvidia(), &LauncherConfig::default()).is_err());

        // A destination inside the read-only game folder is refused before any write.
        let mut targets = fx.targets.clone();
        targets.protected.push(mine_root.clone());
        let err = scan_source(&fx.other_root, TITLE, &targets).unwrap_err().to_string();
        assert!(err.contains("read-only game folder"), "{err}");
        let plan = scan_source(&fx.other_root, TITLE, &fx.targets).unwrap();
        assert!(apply_import(&plan, &targets, &hw_16gb_nvidia(), &LauncherConfig::default()).is_err());
        assert_eq!(snapshot(&mine_root), before, "a refused import changes nothing");
        assert!(!fx.targets.backups_root.exists());
    }

    #[test]
    fn copies_never_leave_their_folder() {
        for bad in ["..\\escape.bin", "../escape.bin", "C:\\Windows\\x.bin", "\\\\server\\share\\x", "\\rooted"] {
            assert!(safe_join(Path::new("C:\\dest"), Path::new(bad)).is_err(), "{bad}");
        }
        assert_eq!(
            safe_join(Path::new("C:\\dest"), Path::new("user1\\Slot~01\\data.bin")).unwrap(),
            Path::new("C:\\dest\\user1\\Slot~01\\data.bin")
        );

        // A symlink inside the source is skipped (where this account may make one).
        let fx = fixture("links");
        let outside = fx.base.join("outside");
        write(&outside.join("secret.bin"), b"not a save");
        let link = fx.other_title.join("saves").join("link");
        #[cfg(windows)]
        let made = std::os::windows::fs::symlink_dir(&outside, &link).is_ok();
        #[cfg(not(windows))]
        let made = std::os::unix::fs::symlink(&outside, &link).is_ok();
        let listing = list_files(&fx.other_title.join("saves")).unwrap();
        assert_eq!(listing.files.len(), 2, "{:?} (symlink made: {made})", listing.files);
        assert!(listing.files.iter().all(|f| !f.starts_with("link")));
    }

    #[test]
    fn imported_settings_keep_only_valid_machine_independent_keys_and_pass_the_guard() {
        let theirs = "\
[picture]
resolution = 3840x2160
upscaler = dlss
upscaler_mode = native
frame_generation = 4x
language = DE
hud_scale = banana
[layer]
pipeline_cache_dir = D:\\Games\\Legend\\cache
keep_graphics_pipelines = on
audio_buffer = normal
[untested]
directional_shadow_quality = 3
made_up_key = 1
";
        // An 8 GB AMD card without DLSS: the guard must repair what does not fit it.
        let hw = HardwareProbe {
            gpu_name: "AMD Radeon RX 7600".to_owned(),
            gpu_vendor: GpuVendor::Amd,
            vram_bytes: 8 << 30,
            fsr_present: true,
            ..HardwareProbe::default()
        };
        let merged = merge_imported_settings(&SettingsIniFile::default(), theirs, &hw, &LauncherConfig::default());
        let ini = &merged.ini;
        assert_eq!(ini.get("language").as_deref(), Some("de"));
        assert_eq!(ini.get("audio_buffer").as_deref(), Some("normal"));
        assert_eq!(ini.get("resolution").as_deref(), Some("1920x1080"), "{:?}", merged.repairs);
        assert_eq!(ini.get("upscaler").as_deref(), Some("fsr"));
        assert_eq!(ini.get("upscaler_mode").as_deref(), Some("balanced"));
        assert_eq!(ini.get("frame_generation").as_deref(), Some("2x"));
        assert_eq!(ini.get("hud_scale").as_deref(), Some("default"));
        assert_eq!(ini.get("pipeline_cache_dir").as_deref(), Some("default"));
        assert_eq!(ini.get("keep_graphics_pipelines").as_deref(), Some("default"));
        assert_eq!(ini.get("directional_shadow_quality"), None);
        assert_eq!(ini.get("made_up_key"), None);
        assert!(!ini.to_text().contains("D:\\"), "{}", ini.to_text());
        let skipped = merged.skipped.join(" | ");
        for key in ["hud_scale", "pipeline_cache_dir", "keep_graphics_pipelines", "directional_shadow_quality", "made_up_key"] {
            assert!(skipped.contains(key), "{key} not reported: {skipped}");
        }
        assert!(!merged.repairs.is_empty());

        // The same file on a 16 GB NVIDIA card with DLSS keeps the 4K / DLSS choice.
        let merged = merge_imported_settings(&SettingsIniFile::default(), theirs, &hw_16gb_nvidia(), &LauncherConfig::default());
        assert_eq!(merged.ini.get("resolution").as_deref(), Some("3840x2160"));
        assert_eq!(merged.ini.get("upscaler").as_deref(), Some("dlss"));
        assert_eq!(merged.ini.get("frame_generation").as_deref(), Some("2x"), "no RTX 50: 4x clamps to 2x");
    }

    #[test]
    fn backup_folder_names_use_the_utc_date() {
        assert_eq!(civil_from_days(0), (1970, 1, 1));
        assert_eq!(utc_stamp(UNIX_EPOCH + std::time::Duration::from_secs(1_797_033_600 + 3_661)), "20261212-010101");
        assert_eq!(civil_from_days(19_782), (2024, 2, 29));
    }

    #[test]
    fn settings_cleanup_backs_up_verifiably_removes_foreign_keys_and_passes_audit() {
        let fx = fixture("settings_cleanup");
        let ini_path = fx.targets.title_dir.join("settings.ini");
        let dirty_bytes = b"\
[picture]
resolution = 1920x1080
upscaler = dlss
upscaler_mode = quality
reflex = on
motion_blur = off
gamma = 15
upscaler_sharpener = 1
ray_reconstruction = on
display_mode = borderless
depth_of_field = off
vignette = off
aim_vignette = off
draw_scale = 1
crowd_density = 1
traffic_density = 1
film_grain = off
weather_fix = on

[untested]
people_texture_limit = ultra
people_props_texture_limit = ultra
deepsurface_quality = ultra
texture_level_bias = 0
texture_streaming_quality = low

[layer]
audio_buffer = high
pipeline_cache_dir = D:\\FastSSD\\LegendPipelines
keep_graphics_pipelines = on
";
        write(&ini_path, dirty_bytes);

        let gpu_8gb = HardwareProbe {
            gpu_name: "NVIDIA GeForce RTX 5060".to_owned(),
            gpu_vendor: GpuVendor::Nvidia,
            vram_bytes: 8 << 30,
            dlss_present: true,
            dlss_fg_present: true,
            fsr_present: true,
            ..HardwareProbe::default()
        };

        let before = SettingsIniFile::load_or_default(&ini_path).unwrap();
        let audit_before = crate::settings_ini::audit_settings_ini(&before, &gpu_8gb);
        assert!(audit_before.needs_attention());
        assert_eq!(audit_before.unknown_keys.len(), 11);
        assert_eq!(audit_before.low_vram_risky_overrides.len(), 5);

        let mut cfg = LauncherConfig::default();
        let (cleaned, report) =
            clean_settings_ini_with_backup(&ini_path, &fx.targets, &gpu_8gb, &mut cfg).unwrap();

        // 1. Verified backup holds exact original bytes plus cleanup manifest.
        let backup_dir = report.backup_dir.as_ref().expect("backup dir created");
        assert!(backup_dir.starts_with(&fx.targets.backups_root));
        assert_eq!(fs::read(backup_dir.join("settings.ini")).unwrap(), dirty_bytes);
        let manifest = fs::read_to_string(backup_dir.join("cleanup-manifest.txt")).unwrap();
        assert!(manifest.contains("removed_unknown = weather_fix = on"), "{manifest}");
        assert!(manifest.contains("removed_untested = people_texture_limit = ultra"), "{manifest}");

        // 2. Valid [picture] and [layer] settings preserved; unsafe ones repaired for 8 GB.
        assert_eq!(cleaned.get("resolution").as_deref(), Some("1920x1080"));
        assert_eq!(cleaned.get("upscaler").as_deref(), Some("dlss"));
        assert_eq!(cleaned.get("upscaler_mode").as_deref(), Some("quality"));
        assert_eq!(cleaned.get("reflex").as_deref(), Some("on"));
        assert_eq!(cleaned.get("motion_blur").as_deref(), Some("off"));
        assert_eq!(cleaned.get("gamma").as_deref(), Some("15"));
        assert_eq!(cleaned.get("audio_buffer").as_deref(), Some("high"));
        assert_eq!(cleaned.get("pipeline_cache_dir").as_deref(), Some(r"D:\FastSSD\LegendPipelines"));
        assert_eq!(cleaned.get("keep_graphics_pipelines").as_deref(), Some("off"));
        assert_eq!(cleaned.get("texture_detail").as_deref(), Some("1 level down"));
        assert_eq!(report.removed_unknown.len(), 11);
        assert_eq!(report.removed_untested.len(), 5);

        // 3. Re-reading from disk passes the audit with zero issues.
        let reloaded = SettingsIniFile::load_or_default(&ini_path).unwrap();
        let audit_after = crate::settings_ini::audit_settings_ini(&reloaded, &gpu_8gb);
        assert!(!audit_after.needs_attention(), "{audit_after:?}");
        assert!(audit_after.unknown_keys.is_empty());
        assert!(audit_after.untested_overrides.is_empty());
    }

    #[test]
    fn settings_cleanup_refuses_to_write_inside_protected_game_folder() {
        let fx = fixture("cleanup_protected");
        let game_dir = fx.base.join("GTA6");
        let bad_ini = game_dir.join("data").join(TITLE).join("settings.ini");
        write(&bad_ini, b"[picture]\nweather_fix = on\n");
        let mut targets = fx.targets.clone();
        targets.protected = vec![game_dir];

        let mut cfg = LauncherConfig::default();
        assert!(clean_settings_ini_with_backup(&bad_ini, &targets, &hw_16gb_nvidia(), &mut cfg).is_err());
        assert_eq!(fs::read(&bad_ini).unwrap(), b"[picture]\nweather_fix = on\n");
        assert!(!targets.backups_root.exists());
    }
}
