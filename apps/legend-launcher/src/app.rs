// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Main `eframe::App` implementation for the Legend Launcher.
//!
//! Modern Obsidian Dark & Legend Orange sidebar layout with 5 focused views:
//! - `Play` (Guided setup checklist on first run, or 4-preset dashboard with `?` benefit popovers)
//! - `Graphics` (Lossless `settings.ini` editor with Stability Guard)
//! - `Saves & Import` (Backup importer & `settings.ini` health/cleanup)
//! - `System` (Paths, automatic crash guards, cache inspector & C64 intro preview)
//! - `Logs & Updates` (Diagnostic log packager, SHA-256 GitHub updater & GPL-3.0-or-later credits)

use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

use egui::{
    Color32, ColorImage, CornerRadius, Margin, Pos2, Rect, Sense, Stroke, StrokeKind, TextureHandle,
    TextureOptions, Ui, Vec2,
};

use crate::c64_intro::{should_show_cold_intro, spawn_preview_window};
use crate::config::{
    COMMUNITY_URL, CURRENT_PRESET_REVISION, ConsoleProfile, DisplayMode, DlssFgBackend, DlssPreset,
    LEGEND_GIT_SHA, LEGEND_VERSION, LauncherConfig, NVIDIA_DLSS_URL, NVIDIA_STREAMLINE_URL, REPO_URL,
    SavedUpscale, decode_png_rgba,
};
use crate::dlss_install::{self, InstallStep};
use crate::i18n::{
    UiLang, dlss_strings, opti_strings, preset_benefits, preset_subtitle, rr_strings, share_strings, strings,
};
use crate::importer::{
    ImportPlan, ImportReport, ImportTargets, SettingsCleanupReport, apply_import,
    clean_settings_ini_with_backup, scan_source,
};
use crate::launcher::{
    LaunchPlan, frame_generation_active, presentation_label, validate_game_exe_readonly,
};
use crate::optiscaler::{
    NrBlock, OptiScan, OptiState, OptiVariant, detect_nvidia_driver, driver_label,
    park_foreign_d3d12core, recommended_links, scan as scan_optiscaler,
    set_enabled as set_optiscaler_enabled, set_nr_enabled, turn_off as turn_optiscaler_off,
};
use crate::ray_reconstruction::{self, RrState};
use crate::settings_ini::{
    AUDIO_BUFFER_CHOICES, AUDIO_REVERB_CHOICES, EXPOSURE_CHOICES, EngineLowest, FRAME_RATE_CHOICES,
    GraphicsSettings, HUD_PLACEMENT_CHOICES, HUD_SCALE_CHOICES, HardwarePreset, LANGUAGE_CHOICES,
    REFLEX_CHOICES, SHARPENING_CHOICES, SWITCH_CHOICES, SettingsIniAudit, SettingsIniFile,
    TEXTURE_DETAIL_CHOICES, IniSection, apply_preset, audit_settings_ini, default_preset_for_hardware,
    give_preset_dlss, preset_dlss_wait_over, preset_keys,
    is_ultrawide_resolution, low_vram_1440p_class, low_vram_1440p_possible,
    migrate_active_preset_if_needed, monitor_aspect_label, monitor_is_ultrawide,
    native_4k_ultra_pool_warning, safe_frame_generation_choices, safe_frame_generator_choices,
    safe_resolution_choices, safe_upscaler_choices, safe_upscaler_mode_choices,
    detach_custom_series_s, guard_player_settings, ultrawide_allowed, ultrawide_switch_resolution,
};
use crate::system_probe::{
    AdapterProbe, GpuVendor, HardwareProbe, HeapAction, NvidiaArch, apply_nvidia_shader_heap_2048_elevated,
    clear_cache_dir_safely, format_bytes, inspect_system, open_with_shell, run_zip_logs,
};
use crate::theme::{
    AMIGA_AMBER, AMIGA_AMBER_HOVER, BEVEL_HIGHLIGHT, BOTTOM_BAR_BG, C64_CYAN, CANVAS_BG,
    FLUXER_INDIGO, FLUXER_INDIGO_HOVER, FORM_ROW_SPACING, INPUT_BORDER, LED_ERR, LED_OK, LED_WARN,
    LEGEND_ORANGE_SOFT, LedStatus, PANEL_RAISED, PANEL_RECESSED, SIDEBAR_BG, SIDEBAR_WIDTH,
    TEXT_DARK, TEXT_MUTED, TEXT_PRIMARY, TEXT_SECONDARY, amber_cta_button, apply_workbench_style,
    callout_banner, callout_with_button, combo_row, danger_button, help_icon_button, install_system_fonts, led_pill,
    orange_button, orange_row_button, page_header, paint_sunset_line, section_heading, segment_button, setup_step_row, sidebar_nav_item,
    steel_button, workbench_card,
};
use crate::updater::{
    InstallState, ReleaseInfo, UpdateCheckState, check_latest_release, download_and_stage_release,
    download_from_github, spawn_apply_staged_update,
};

const ICON_PNG: &[u8] = include_bytes!("../assets/ui/icon.png");

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Tab {
    Play,
    Graphics,
    Saves,
    System,
    LogsUpdates,
}

impl Tab {
    #[cfg(test)]
    const ALL: [Self; 5] = [
        Self::Play,
        Self::Graphics,
        Self::Saves,
        Self::System,
        Self::LogsUpdates,
    ];
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum GfxView {
    Settings,
    Upscalers,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ConfirmClearKind {
    Shaders,
    Pipelines,
}

/// The import dialog: the scan's findings to review, then what was done.
#[derive(Debug, Clone)]
enum ImportDialog {
    Review(ImportPlan),
    Done(ImportReport),
}

/// The foreign / risky `settings.ini` cleanup dialog.
#[derive(Debug, Clone)]
enum SettingsCleanupDialog {
    Review,
    Done(SettingsCleanupReport),
}

/// The popup that installs what is missing of NVIDIA's DLSS.
#[derive(Debug, Clone, Copy, Default)]
struct DlssPopup {
    /// NVIDIA's licence, asked for anew each time the popup opens.
    accepted: bool,
}

/// Where the hardware check stands. Until one is back, `hw` may be a stand-in that says nothing of
/// the card (no warning, no Windows build), so nothing that acts on it is done: no start, no
/// preset, no repair, no Stability Guard.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum ProbeState {
    /// The newest check asked for, by its number, is on its way.
    Pending { number: u64 },
    /// `hw` is what the last check found.
    Ready,
    /// The last check ended without a result. `hw` says so the way it says that no card passed,
    /// so the game is not started, and nothing else: no file is read for it.
    Failed,
}

/// What one hardware check found, on a thread of its own.
struct ProbeResult {
    adapter: AdapterProbe,
    hw: HardwareProbe,
    /// With the NVIDIA driver's version ([`OptiScan::nvidia_driver`]).
    opti: OptiScan,
}

impl ProbeResult {
    /// The whole check, the files as `cfg` and `settings.ini`'s cache folder `pipelines` say.
    fn detect(cfg: &LauncherConfig, pipelines: &str) -> Self {
        let adapter = AdapterProbe::detect();
        let hw = inspect_system(&adapter, cfg, pipelines);
        let nvidia_driver = if hw.gpu_vendor == GpuVendor::Nvidia {
            detect_nvidia_driver()
        } else {
            None
        };
        let game_dir = cfg.valid_game_exe().and_then(|p| p.parent().map(Path::to_path_buf));
        let opti = scan_optiscaler(&cfg.resolved_runtime_root(), game_dir.as_deref(), nvidia_driver);
        Self { adapter, hw, opti }
    }
}

/// A check's result, or why it has none, under the number it was asked for with.
type ProbeSlot = Arc<Mutex<Option<(u64, Result<ProbeResult, String>)>>>;

/// Leaves a check's result for the UI thread, unless a newer check's is already there.
fn deliver_probe(slot: &ProbeSlot, number: u64, done: Result<ProbeResult, String>) {
    let mut there = slot.lock().unwrap_or_else(std::sync::PoisonError::into_inner);
    if there.as_ref().is_none_or(|(newest, _)| *newest < number) {
        *there = Some((number, done));
    }
}

/// A panic's message, where it has one.
fn panic_text(panic: &(dyn std::any::Any + Send)) -> String {
    let said = panic
        .downcast_ref::<&str>()
        .map(|s| (*s).to_owned())
        .or_else(|| panic.downcast_ref::<String>().cloned());
    format!("panic: {}", said.unwrap_or_default())
}

/// What the launcher's start found of its two files. What is done with them needs the first
/// hardware check's result ([`LegendApp::first_look`]), which looks for `settings.ini` again.
#[derive(Debug, Clone, Copy)]
struct Startup {
    cfg_existed: bool,
    ini_existed: bool,
}

pub struct LegendApp {
    tab: Tab,
    gfx_view: GfxView,
    lang: UiLang,
    cfg: LauncherConfig,
    cfg_path: PathBuf,
    ini: SettingsIniFile,
    /// `settings.ini` as the launcher last read or wrote it: what changed on disk since, the
    /// game's own menu wrote.
    ini_read: SettingsIniFile,
    ini_path: PathBuf,
    gfx: GraphicsSettings,
    /// The preset set since `settings.ini` was last saved: the next save writes its keys
    /// ([`preset_keys`]) as it set them, also where that is `default` over a value the launcher
    /// does not offer.
    preset_unsaved: Option<HardwarePreset>,
    hw: HardwareProbe,
    opti: OptiScan,
    probe: ProbeState,
    /// The number of the newest hardware check asked for.
    probe_number: u64,
    probe_slot: ProbeSlot,
    /// The settings the newest check read the files with. Where they changed while it ran, the
    /// files are read again when it is back; so too where they were read again meanwhile
    /// ([`Self::refresh_probe`] takes this away), since what it read of them is older then.
    probe_made_for: Option<(LauncherConfig, String)>,
    /// What the last check found of the cards; none before the first is back, nor after one that
    /// ended without a result.
    adapter: Option<AdapterProbe>,
    /// Waits for the first check that passes ([`Self::first_look`]).
    startup: Option<Startup>,
    dirty_settings: bool,
    status_line: String,
    status_is_error: bool,

    icon_tex: Option<TextureHandle>,

    update_state: Arc<Mutex<UpdateCheckState>>,
    install_state: Arc<Mutex<InstallState>>,
    install_progress_bytes: Arc<AtomicU64>,

    dlss_popup: Option<DlssPopup>,
    dlss_work: Arc<dlss_install::Work>,

    zip_logs_running: Arc<AtomicBool>,
    zip_logs_result: Arc<Mutex<Option<Result<String, String>>>>,

    preview_intro_active: Arc<AtomicBool>,
    confirm_clear: Option<ConfirmClearKind>,
    import_dialog: Option<ImportDialog>,
    settings_audit: SettingsIniAudit,
    settings_audit_dismissed: bool,
    cleanup_dialog: Option<SettingsCleanupDialog>,
    preset_help: Option<HardwarePreset>,
    nv_heap_pending: bool,

    /// Set right before closing the egui window to hand off cleanly to `Legend-FAC.exe run ...`.
    pending_launch: Arc<Mutex<Option<LaunchPlan>>>,
}

impl LegendApp {
    pub fn new(
        cc: &eframe::CreationContext<'_>,
        pending_launch: Arc<Mutex<Option<LaunchPlan>>>,
        initial_zoom: f32,
    ) -> Self {
        install_system_fonts(&cc.egui_ctx);
        apply_workbench_style(&cc.egui_ctx);
        cc.egui_ctx.set_zoom_factor(initial_zoom);

        let (cfg, cfg_path, cfg_existed) = LauncherConfig::load_with_status();
        let lang = cfg.ui_language.unwrap_or_else(UiLang::detect_system);
        let ini_path = cfg.resolved_settings_ini();
        let ini_existed = ini_path.is_file();
        let ini = SettingsIniFile::load_or_default(&ini_path).unwrap_or_default();
        let gfx = GraphicsSettings::from_ini(&ini);

        let icon_tex = load_texture(&cc.egui_ctx, "legend_icon", ICON_PNG);
        let update_state = Arc::new(Mutex::new(UpdateCheckState::Idle));

        let mut app = Self {
            tab: Tab::Play,
            gfx_view: GfxView::Settings,
            lang,
            cfg,
            cfg_path,
            ini_read: ini.clone(),
            ini,
            ini_path,
            gfx,
            preset_unsaved: None,
            // A stand-in until the check below is back.
            hw: HardwareProbe::default(),
            opti: OptiScan::default(),
            probe: ProbeState::Pending { number: 0 },
            probe_number: 0,
            probe_slot: Arc::default(),
            probe_made_for: None,
            adapter: None,
            startup: Some(Startup { cfg_existed, ini_existed }),
            dirty_settings: false,
            status_line: String::new(),
            status_is_error: false,
            icon_tex,
            update_state,
            install_state: Arc::new(Mutex::new(InstallState::Idle)),
            install_progress_bytes: Arc::new(AtomicU64::new(0)),
            dlss_popup: None,
            dlss_work: Arc::default(),
            zip_logs_running: Arc::new(AtomicBool::new(false)),
            zip_logs_result: Arc::new(Mutex::new(None)),
            preview_intro_active: Arc::new(AtomicBool::new(false)),
            confirm_clear: None,
            import_dialog: None,
            settings_audit: SettingsIniAudit::default(),
            settings_audit_dismissed: false,
            cleanup_dialog: None,
            preset_help: None,
            nv_heap_pending: false,
            pending_launch,
        };

        app.start_probe(&cc.egui_ctx);
        if app.cfg.check_updates_on_startup {
            app.trigger_update_check(cc.egui_ctx.clone());
        }

        app
    }

    /// Starts a hardware check on a thread of its own: the window opens, and stays responsive,
    /// while a driver takes its time over the D3D12 devices.
    fn start_probe(&mut self, ctx: &egui::Context) {
        let (cfg, pipelines) = (self.cfg.clone(), self.gfx.pipeline_cache_dir.clone());
        self.start_probe_with(ctx, move || ProbeResult::detect(&cfg, &pipelines));
    }

    /// Starts `work` as the newest hardware check. What it finds is taken by
    /// [`Self::poll_background_results`]; one that ends without a result (it panicked, or no thread
    /// could be made for it) leaves why, and the check counts as failed.
    fn start_probe_with(&mut self, ctx: &egui::Context, work: impl FnOnce() -> ProbeResult + Send + 'static) {
        self.probe_number += 1;
        let number = self.probe_number;
        self.probe = ProbeState::Pending { number };
        self.probe_made_for = Some((self.cfg.clone(), self.gfx.pipeline_cache_dir.clone()));
        let (slot, ctx) = (self.probe_slot.clone(), ctx.clone());
        let started = std::thread::Builder::new()
            .name("legend-hardware-check".to_owned())
            .spawn(move || {
                let done = std::panic::catch_unwind(std::panic::AssertUnwindSafe(work))
                    .map_err(|panic| panic_text(panic.as_ref()));
                deliver_probe(&slot, number, done);
                ctx.request_repaint();
            });
        if let Err(e) = started {
            deliver_probe(&self.probe_slot, number, Err(e.to_string()));
        }
    }

    /// Whether a hardware check is on its way: until it is back nothing that acts on `hw` is done.
    fn probe_pending(&self) -> bool {
        matches!(self.probe, ProbeState::Pending { .. })
    }

    /// Takes what the newest hardware check found. Until one passes, each does what the start
    /// waited for ([`Self::first_look`]), which waits on where it does not pass; after it, one is a
    /// rescan. Of a check that ended without a result nothing is run again here, where a panic
    /// would close the launcher: it leaves no card to read the files for, so
    /// [`Self::refresh_probe`] reads nothing either until a rescan finds one.
    fn take_probe(&mut self, done: Result<ProbeResult, String>) {
        let made_for = self.probe_made_for.take();
        let failed = done.is_err();
        let current = (self.cfg.clone(), self.gfx.pipeline_cache_dir.clone());
        let (adapter, hw, opti) = match done {
            Ok(found) if made_for.as_ref() == Some(&current) => (Some(found.adapter), found.hw, found.opti),
            Ok(found) => {
                // Read for other folders than there are now, or before a newer look at them: the
                // files are read again.
                let hw = inspect_system(&found.adapter, &self.cfg, &self.gfx.pipeline_cache_dir);
                let root = self.cfg.resolved_runtime_root();
                let opti = scan_optiscaler(&root, self.game_dir().as_deref(), found.opti.nvidia_driver);
                (Some(found.adapter), hw, opti)
            }
            Err(why) => {
                let why = format!("{}\n({why})", strings(self.lang).probe_failed);
                (None, HardwareProbe::without_result(why), OptiScan::default())
            }
        };
        self.adapter = adapter;
        self.probe = if failed { ProbeState::Failed } else { ProbeState::Ready };
        match self.startup.take() {
            Some(startup) => {
                self.hw = hw;
                self.opti = opti;
                self.first_look(startup);
            }
            None => {
                self.nv_heap_pending |= self.hw.needs_nvidia_shader_heap_fix();
                self.hw = hw;
                self.opti = opti;
                self.settle_preset();
                self.nv_heap_pending = self.hw.heap_action(self.nv_heap_pending) != HeapAction::Ready;
                self.settings_audit = audit_settings_ini(&self.ini, &self.hw);
                if !failed {
                    self.sync_optiscaler_coupling();
                    self.set_status("Hardware, runtime DLLs, and cache refreshed.", false);
                }
            }
        }
        if failed {
            self.set_status(strings(self.lang).probe_failed, true);
        }
    }

    /// What the start waited for the first hardware check for, done once: a first preset where
    /// neither file was there, else the preset's update and the Stability Guard's repairs; then the
    /// check of `settings.ini` and OptiScaler's coupling. A check that came to no result, or found
    /// a card that failed it, does none of this: the start waits on for the first that passes,
    /// which a rescan makes.
    fn first_look(&mut self, startup: Startup) {
        // While the checks ran, the game may have been picked, with a settings.ini of its own at
        // its place, or the settings saved: a settings.ini there now gets no first preset over it.
        let ini_existed = startup.ini_existed || self.ini_path.is_file();
        if self.hw.gpu_warning.is_some() {
            self.startup = Some(startup);
            self.set_status("D3D12 hardware check failed — see System for details.", false);
        } else if !startup.cfg_existed && !ini_existed && self.hw.vram_bytes != 0 {
            let initial_preset = default_preset_for_hardware(&self.hw);
            apply_preset(initial_preset, &self.hw, &mut self.cfg, &mut self.gfx);
            self.cfg.active_preset_revision = CURRENT_PRESET_REVISION;
            self.preset_unsaved = Some(initial_preset);
            let _ = self.cfg.save(&self.cfg_path);
            let _ = self.save_ini(self.ini_path.clone());
        } else {
            let custom = detach_custom_series_s(&self.hw, &mut self.cfg, &self.gfx);
            let migrated = migrate_active_preset_if_needed(&self.hw, &mut self.cfg, &mut self.gfx);
            let fixes = guard_player_settings(&self.hw, &mut self.cfg, &mut self.gfx);
            if migrated.is_some() {
                self.preset_unsaved = migrated;
            }
            if custom || migrated.is_some() || !fixes.is_empty() {
                let _ = self.cfg.save(&self.cfg_path);
                let _ = self.save_ini(self.ini_path.clone());
                let said = match (migrated, fixes.len()) {
                    (Some(preset), 0) => format!(
                        "Updated preset \"{}\" to v{LEGEND_VERSION} defaults.",
                        preset.title_for(&self.hw)
                    ),
                    (Some(preset), n) => format!(
                        "Updated preset \"{}\" and auto-repaired {n} setting(s).",
                        preset.title_for(&self.hw)
                    ),
                    (None, 0) => String::new(),
                    (None, n) => format!("Stability Guard auto-repaired {n} setting(s)."),
                };
                if !said.is_empty() {
                    self.set_status(said, false);
                }
            }
            self.settle_preset();
        }

        self.gfx.engine_lowest = EngineLowest::Keep;
        self.settings_audit = if ini_existed {
            audit_settings_ini(&self.ini, &self.hw)
        } else {
            SettingsIniAudit::default()
        };
        if self.hw.gpu_warning.is_none() {
            if self.settings_audit.needs_attention() {
                self.set_status(format!("settings.ini: {}", self.settings_audit.short_summary()), false);
            }
            self.sync_optiscaler_coupling();
        }
    }

    fn set_status(&mut self, msg: impl Into<String>, is_error: bool) {
        self.status_line = msg.into();
        self.status_is_error = is_error;
    }

    fn has_valid_game(&self) -> bool {
        self.cfg.valid_game_exe().is_some()
    }

    fn can_launch(&self) -> bool {
        self.probe == ProbeState::Ready
            && self.has_valid_game()
            && !self.hw.missing_win10_agility_sdk()
            && self.hw.gpu_warning.is_none()
    }

    fn system_attention_count(&self) -> usize {
        let mut count = 0usize;
        if self.hw.gpu_warning.is_some() {
            count += 1;
        }
        if self.hw.missing_win10_agility_sdk() {
            count += 1;
        }
        if self.hw.needs_nvidia_shader_heap_fix() {
            count += 1;
        }
        count
    }

    fn saves_attention_count(&self) -> usize {
        usize::from(self.settings_audit.needs_attention() && !self.settings_audit_dismissed)
    }

    fn available_update_tag(&self) -> Option<String> {
        self.update_state
            .lock()
            .ok()
            .and_then(|g| match &*g {
                UpdateCheckState::UpdateAvailable(info) => Some(info.tag.clone()),
                _ => None,
            })
    }

    /// Reads the files again for the card the last hardware check found; the cards are not asked
    /// again (that is [`Self::start_probe`]). Before the first check is back there is nothing to
    /// read them for: it reads them itself. Nor after one that ended without a result: what
    /// panicked on its thread is not run on the UI thread, a rescan reads them.
    fn refresh_probe(&mut self) {
        let Some(adapter) = &self.adapter else {
            return;
        };
        self.nv_heap_pending |= self.hw.needs_nvidia_shader_heap_fix();
        self.hw = inspect_system(adapter, &self.cfg, &self.gfx.pipeline_cache_dir);
        // A check on its way read the files before this: of what it finds only the cards count.
        self.probe_made_for = None;
        self.settle_preset();
        self.nv_heap_pending = self.hw.heap_action(self.nv_heap_pending) != HeapAction::Ready;
        self.settings_audit = audit_settings_ini(&self.ini, &self.hw);
        self.opti = scan_optiscaler(
            &self.cfg.resolved_runtime_root(),
            self.game_dir().as_deref(),
            self.opti.nvidia_driver,
        );
    }

    /// Whether the folders were changed to ones with a `settings.ini` that was not read yet: ours
    /// must not be written over it.
    fn unread_ini_there(&self) -> bool {
        let ini = self.cfg.resolved_settings_ini();
        ini != self.ini_path && ini.is_file()
    }

    /// A preset set without DLSS takes it as soon as a look at the system finds the files, however
    /// they came there.
    fn settle_preset(&mut self) {
        if self.unread_ini_there() {
            return;
        }
        if preset_dlss_wait_over(&self.hw, &self.cfg) {
            self.end_dlss_wait();
            return;
        }
        let waited = self.cfg.preset_waits_for_dlss;
        // Without the files this only notes that the preset waits for them.
        let _ = give_preset_dlss(&self.hw, &mut self.cfg, &mut self.gfx);
        if waited != self.cfg.preset_waits_for_dlss {
            let _ = self.cfg.save(&self.cfg_path);
        }
    }

    /// The files a preset waited for are there. `settings.ini` is read again, since the game's own
    /// menu may have written it meanwhile, and only the upscaler and its sharpening are set there,
    /// each only where it changes; the rest stays as the file has it. The wait ends once both
    /// files are saved: until then each look at the system tries again.
    fn end_dlss_wait(&mut self) {
        // Settings not saved yet at a new place: their save there ends the wait.
        if self.cfg.resolved_settings_ini() != self.ini_path {
            return;
        }
        let mut disk = match SettingsIniFile::load_or_default(&self.ini_path) {
            Ok(ini) => ini,
            Err(e) => {
                self.set_status(format!("Failed reading settings.ini: {e}"), true);
                return;
            }
        };
        let was = GraphicsSettings::from_ini(&disk);
        let mut fresh = was.clone();
        if give_preset_dlss(&self.hw, &mut self.cfg, &mut fresh) {
            // Only what changed is written: a value the launcher does not offer (a sharpening of
            // 0.35 set by hand, say) reads as `default` here, and stays as the file has it.
            let given: Vec<(&str, &str)> = [
                ("upscaler", &was.upscaler, &fresh.upscaler),
                ("upscaler_sharpening", &was.upscaler_sharpening, &fresh.upscaler_sharpening),
            ]
            .into_iter()
            .filter(|(_, before, after)| before != after)
            .map(|(key, _, after)| (key, after.as_str()))
            .collect();
            for &(key, value) in &given {
                disk.set(key, value, IniSection::Picture);
            }
            if !given.is_empty()
                && let Err(e) = disk.save(&self.ini_path)
            {
                self.set_status(format!("Could not save settings.ini: {e}"), true);
                return;
            }
            for &(key, value) in &given {
                self.ini.set(key, value, IniSection::Picture);
                self.ini_read.set(key, value, IniSection::Picture);
            }
            // What was picked here and is not saved yet stays picked.
            if self.gfx.upscaler == was.upscaler {
                self.gfx.upscaler = fresh.upscaler;
            }
            if self.gfx.upscaler_sharpening == was.upscaler_sharpening {
                self.gfx.upscaler_sharpening = fresh.upscaler_sharpening;
            }
        }
        self.cfg.preset_waits_for_dlss = false;
        if let Err(e) = self.cfg.save(&self.cfg_path) {
            self.cfg.preset_waits_for_dlss = true;
            self.set_status(format!("Could not save launcher config: {e}"), true);
        }
    }

    fn reload_ini_from_disk(&mut self) {
        self.ini_path = self.cfg.resolved_settings_ini();
        match SettingsIniFile::load_or_default(&self.ini_path) {
            Ok(ini) => {
                self.gfx = GraphicsSettings::from_ini(&ini);
                self.ini_read = ini.clone();
                self.ini = ini;
                // What a preset set and was not saved is read over.
                self.preset_unsaved = None;
                self.dirty_settings = false;
                self.settings_audit_dismissed = false;
                self.refresh_probe();
                self.set_status(format!("Loaded {}", self.ini_path.display()), false);
            }
            Err(e) => {
                self.set_status(format!("Failed reading settings.ini: {e}"), true);
            }
        }
    }

    /// Whether the Stability Guard may judge the settings: not on a stand-in for the card, which
    /// would take Reflex from an NVIDIA card, say, nor on a card that failed the check.
    fn guard_may_judge(&self) -> bool {
        !self.probe_pending() && self.hw.gpu_warning.is_none()
    }

    fn save_all(&mut self) -> bool {
        if self.guard_may_judge() {
            let _ = guard_player_settings(&self.hw, &mut self.cfg, &mut self.gfx);
        }
        if !self.write_settings() {
            return false;
        }
        self.refresh_probe();
        true
    }

    /// The launcher's own file and the game's, as the settings are now.
    fn write_settings(&mut self) -> bool {
        if let Err(e) = self.cfg.save(&self.cfg_path) {
            self.set_status(format!("Could not save launcher config: {e}"), true);
            return false;
        }
        if let Err(e) = self.save_ini(self.cfg.resolved_settings_ini()) {
            self.set_status(format!("Could not save settings.ini: {e}"), true);
            return false;
        }
        self.gfx.engine_lowest = EngineLowest::Keep;
        self.dirty_settings = false;
        true
    }

    /// Writes the settings into `settings.ini` at `ini_path`: only the keys changed here, and those
    /// of a preset set since the last save ([`Self::preset_unsaved`]); every other key stays as the
    /// file has it ([`SettingsIniFile::merged_into`]). So a value the launcher does not offer and
    /// shows as `default` (a sharpening of 0.35 set by hand, say) stays at every save that does not
    /// change it, not only at the first. Where the game's own menu changed the file since the
    /// launcher read it, what it wrote stays as far as the Stability Guard allows it
    /// ([`Self::guard_merged`]), and the settings shown are read from the result.
    fn save_ini(&mut self, ini_path: PathBuf) -> anyhow::Result<()> {
        let mut mine = self.ini.clone();
        self.gfx.apply_to_ini(&mut mine);
        let on_disk = if ini_path == self.ini_path {
            match std::fs::read(&ini_path) {
                Ok(bytes) => Some(SettingsIniFile::parse(&SettingsIniFile::decode_bytes(&bytes))),
                Err(e) if e.kind() == std::io::ErrorKind::NotFound => None,
                Err(e) => return Err(anyhow::Error::new(e).context(format!("reading {}", ini_path.display()))),
            }
        } else {
            None
        };
        let menu_wrote = on_disk.as_ref().is_some_and(|disk| *disk != self.ini_read);
        // What a save writes where nothing was changed here: the file as read, with the settings
        // shown of it. A preset's keys count as changed, whatever they read as.
        let mut untouched = self.ini_read.clone();
        GraphicsSettings::from_ini(&self.ini_read).apply_to_ini(&mut untouched);
        let untouched = untouched.without_keys(&self.preset_unsaved.map(preset_keys).unwrap_or_default());
        // With no file there (or at a new place) what the launcher holds of it takes its place.
        let merged = mine.merged_into(&untouched, on_disk.unwrap_or_else(|| self.ini.clone()));
        let ini = if menu_wrote { self.guard_merged(merged) } else { merged };
        ini.save(&ini_path)?;
        if menu_wrote {
            self.gfx = GraphicsSettings::from_ini(&ini);
        }
        self.ini_read = ini.clone();
        self.ini = ini;
        self.ini_path = ini_path;
        self.preset_unsaved = None;
        if self.guard_may_judge() && detach_custom_series_s(&self.hw, &mut self.cfg, &self.gfx) {
            self.cfg.save(&self.cfg_path)?;
        }
        Ok(())
    }

    /// What a save took in from the game's own menu is held to the Stability Guard as the
    /// launcher's own settings were before it: the game is started with what is saved. Only the
    /// keys it repairs are set, every other one stays as merged, also a value the launcher does not
    /// offer. The launcher's own file is not judged here: it was before it was saved.
    fn guard_merged(&self, merged: SettingsIniFile) -> SettingsIniFile {
        if !self.guard_may_judge() {
            return merged;
        }
        let read = GraphicsSettings::from_ini(&merged);
        let mut repaired = read.clone();
        if guard_player_settings(&self.hw, &mut self.cfg.clone(), &mut repaired).is_empty() {
            return merged;
        }
        let (mut before, mut after) = (merged.clone(), merged.clone());
        read.apply_to_ini(&mut before);
        repaired.apply_to_ini(&mut after);
        after.merged_into(&before, merged)
    }

    fn pick_game_exe(&mut self) {
        if let Some(path) = rfd::FileDialog::new()
            .set_title("Select Xbox Series Title Executable (Read-Only)")
            .add_filter("Title Executable", &["exe"])
            .pick_file()
        {
            match validate_game_exe_readonly(&path) {
                Ok(()) => {
                    self.cfg.game_exe = path.to_string_lossy().into_owned();
                    let _ = self.cfg.save(&self.cfg_path);
                    self.reload_ini_from_disk();
                    self.set_status(
                        format!("Game verified (TitleId {}).", self.cfg.resolved_title_id()),
                        false,
                    );
                }
                Err(e) => self.set_status(format!("{e}"), true),
            }
        }
    }

    // Legend[FAC] (FiXaFAiL): the same guard protects direct calls and the reset button.
    fn keeps_original_profile(&self) -> bool {
        self.hw.is_low_vram_gpu() && self.cfg.original_on_small_card
    }

    fn apply_selected_preset(&mut self, preset: HardwarePreset) {
        if self.probe_pending() || self.keeps_original_profile() || !preset.available(&self.hw) {
            return;
        }
        apply_preset(preset, &self.hw, &mut self.cfg, &mut self.gfx);
        self.cfg.active_preset_revision = CURRENT_PRESET_REVISION;
        self.preset_unsaved = Some(preset);
        if self.save_all() {
            self.set_status(format!("Preset: {}", preset.title_for(&self.hw)), false);
        }
    }

    fn apply_nv_heap_fix_now(&mut self) -> bool {
        if self.probe_pending() {
            return false;
        }
        // A manual repair button can have a stale probe. Launch already refreshed on save.
        self.refresh_probe();
        self.check_nv_heap(Self::offer_nv_heap_repair, Self::refresh_probe)
    }

    fn offer_nv_heap_repair(&self) -> anyhow::Result<bool> {
        let s = strings(self.lang);
        let Some(exe) = self.cfg.resolved_runtime_exe() else {
            anyhow::bail!("Legend-FAC.exe");
        };
        let approved = rfd::MessageDialog::new()
            .set_level(rfd::MessageLevel::Warning)
            .set_title(s.heap_required)
            .set_description(s.heap_prompt)
            .set_buttons(rfd::MessageButtons::OkCancel)
            .show();
        if approved != rfd::MessageDialogResult::Ok {
            return Ok(false);
        }
        apply_nvidia_shader_heap_2048_elevated(&exe)
    }

    fn check_nv_heap(
        &mut self,
        repair: impl FnOnce(&Self) -> anyhow::Result<bool>,
        refresh: impl FnOnce(&mut Self),
    ) -> bool {
        let s = strings(self.lang);
        match self.hw.heap_action(self.nv_heap_pending) {
            HeapAction::Ready => return true,
            HeapAction::Block => {
                self.set_status(s.heap_blocked, true);
                return false;
            }
            HeapAction::Offer => {}
        }
        self.nv_heap_pending = true;
        match repair(self) {
            Ok(true) => {
                // Read the effective setting again from the launcher process.
                refresh(self);
                if self.hw.verified_heap_repair() {
                    self.set_status(s.heap_verified, false);
                    return true;
                }
                self.set_status(s.heap_blocked, true);
            }
            Ok(false) => self.set_status(s.heap_cancelled, true),
            Err(e) => self.set_status(format!("{} ({e:#})", s.heap_blocked), true),
        }
        false
    }

    fn trigger_update_check(&self, ctx: egui::Context) {
        if let Ok(mut guard) = self.update_state.lock() {
            if matches!(*guard, UpdateCheckState::Checking) {
                return;
            }
            *guard = UpdateCheckState::Checking;
        }
        let slot = self.update_state.clone();
        std::thread::spawn(move || {
            let result = check_latest_release();
            if let Ok(mut guard) = slot.lock() {
                *guard = result;
            }
            ctx.request_repaint();
        });
    }

    fn trigger_verified_install(&self, release: ReleaseInfo, ctx: egui::Context) {
        let total = release.zip_asset.as_ref().map_or(0, |z| z.size);
        let install_dir = std::env::current_exe()
            .ok()
            .and_then(|p| p.parent().map(std::path::Path::to_path_buf))
            .unwrap_or_else(|| self.cfg.resolved_runtime_root());
        self.install_progress_bytes.store(0, Ordering::Relaxed);
        if let Ok(mut guard) = self.install_state.lock() {
            *guard = InstallState::Working {
                stage: format!("Downloading & verifying {}...", release.tag),
                bytes_total: total,
            };
        }
        let state = self.install_state.clone();
        let progress = self.install_progress_bytes.clone();
        std::thread::spawn(move || {
            match download_and_stage_release(&release, &install_dir, progress) {
                Ok((staging_dir, files_count)) => {
                    let relaunching = spawn_apply_staged_update(&staging_dir, &install_dir).is_ok();
                    if let Ok(mut guard) = state.lock() {
                        *guard = InstallState::StagedReady {
                            staging_dir,
                            files_count,
                            relaunching,
                        };
                    }
                    if relaunching {
                        ctx.send_viewport_cmd(egui::ViewportCommand::Close);
                    }
                }
                Err(e) => {
                    if let Ok(mut guard) = state.lock() {
                        *guard = InstallState::Failed(format!("{e:#}"));
                    }
                }
            }
            ctx.request_repaint();
        });
    }

    fn open_dlss_popup(&mut self) {
        if self.probe_pending() {
            return;
        }
        self.dlss_work.forget();
        self.dlss_popup = Some(DlssPopup::default());
    }

    /// Whether NVIDIA's files are still on their way, which is said then: the game must not start
    /// with half of them, nor an update close the launcher under them.
    fn dlss_still_comes(&mut self) -> bool {
        let running = self.dlss_work.running();
        if running {
            self.set_status(dlss_strings(self.lang).wait, true);
        }
        running
    }

    /// Downloads what the card can use and does not have, on a thread of its own. Only from the
    /// popup's button, which needs NVIDIA's licence accepted.
    fn trigger_dlss_install(&self, ctx: egui::Context) {
        let files = dlss_install::missing(&self.hw);
        let Some(&library) = files.first() else {
            return;
        };
        let of = files.len();
        let work = self.dlss_work.clone();
        if !work.begin(library, of) {
            return;
        }
        let (cfg, folder, t) = (self.cfg.clone(), self.cfg.dlss_target(), dlss_strings(self.lang));
        std::thread::spawn(move || {
            let allowed = |folder: &Path| {
                cfg.outside_title(folder, "dlss")
                    .map_err(|_| anyhow::anyhow!("{} ({})", t.in_game_folder, folder.display()))
            };
            work.run(|| {
                work.install(&files, &folder, allowed, |nth, library| {
                    work.fetching(nth, of, library);
                    ctx.request_repaint();
                    download_from_github(&library.url(), work.bytes.clone())
                })
            });
            ctx.request_repaint();
        });
    }

    /// What a download came to, in words, and whether that is an error.
    fn dlss_outcome(&self, step: &InstallStep) -> Option<(String, bool)> {
        let t = dlss_strings(self.lang);
        Some(match step {
            InstallStep::Idle | InstallStep::Fetching { .. } => return None,
            InstallStep::Done { installed, kept } => {
                let new = (!installed.is_empty()).then(|| t.done.to_owned());
                let old = (!kept.is_empty()).then(|| t.kept.replace("{files}", &kept.join(", ")));
                (new.into_iter().chain(old).collect::<Vec<_>>().join(" "), false)
            }
            InstallStep::Failed { installed, why } if installed.is_empty() => (format!("{} ({why})", t.failed), true),
            InstallStep::Failed { installed, why } => {
                (format!("{} ({why})", t.partly.replace("{files}", &installed.join(", "))), true)
            }
        })
    }

    /// Opens a folder for the player's own files, made first if it is not there. None is made in the
    /// title's folder.
    fn open_own_folder(&mut self, folder: &Path) {
        let made = if folder.is_dir() {
            Ok(())
        } else if self.cfg.outside_title(folder, "dlss").is_err() {
            Err(dlss_strings(self.lang).in_game_folder.to_owned())
        } else {
            std::fs::create_dir_all(folder).map_err(|e| e.to_string())
        };
        match made {
            Ok(()) => open_with_shell(&folder.to_string_lossy()),
            Err(why) => self.set_status(format!("{why} ({})", folder.display()), true),
        }
    }

    /// What an update of Legend itself is doing, if one is on its way: it closes the launcher when it
    /// is done, so nothing that takes a while is begun under it.
    fn update_on_its_way(&self) -> Option<String> {
        match &*self.install_state.lock().ok()? {
            InstallState::Working { stage, .. } => Some(stage.clone()),
            _ => None,
        }
    }

    fn trigger_zip_logs(&mut self, ctx: egui::Context) {
        if self.zip_logs_running.swap(true, Ordering::AcqRel) {
            return;
        }
        let cfg = self.cfg.clone();
        let running = self.zip_logs_running.clone();
        let slot = self.zip_logs_result.clone();
        self.set_status("Packaging diagnostic logs via Legend zip-logs...", false);
        std::thread::spawn(move || {
            let res = run_zip_logs(&cfg).map_err(|e| format!("{e:#}"));
            if let Ok(mut guard) = slot.lock() {
                *guard = Some(res);
            }
            running.store(false, Ordering::Release);
            ctx.request_repaint();
        });
    }

    fn poll_background_results(&mut self) {
        // Only the newest check counts; an older one's result is dropped.
        let probed = self.probe_slot.lock().unwrap_or_else(std::sync::PoisonError::into_inner).take();
        if let Some((number, done)) = probed
            && self.probe == (ProbeState::Pending { number })
        {
            self.take_probe(done);
        }
        let taken = self
            .zip_logs_result
            .lock()
            .ok()
            .and_then(|mut guard| guard.take());
        if let Some(res) = taken {
            match res {
                Ok(msg) => self.set_status(msg, false),
                Err(err) => self.set_status(err, true),
            }
        }
        if let Some(step) = self.dlss_work.news() {
            self.refresh_probe();
            if let Some((said, is_error)) = self.dlss_outcome(&step) {
                self.set_status(said, is_error);
            }
        }
    }

    fn handle_launch_click(&mut self, ctx: &egui::Context) {
        if self.probe_pending() || self.dlss_still_comes() {
            return;
        }
        if !self.save_all() || self.hw.gpu_warning.is_some() {
            return;
        }
        if !self.check_nv_heap(Self::offer_nv_heap_repair, Self::refresh_probe) {
            return;
        }
        match LaunchPlan::build(
            &self.cfg,
            &self.gfx,
            self.hw.vram_gib(),
            self.hw.hags == Some(true),
            ray_reconstruction::wanted(&self.cfg, &self.hw, &self.gfx),
            false,
        ) {
            Ok(plan) => {
                if let Ok(mut guard) = self.pending_launch.lock() {
                    *guard = Some(plan);
                }
                ctx.send_viewport_cmd(egui::ViewportCommand::Close);
            }
            Err(e) => {
                self.set_status(format!("Cannot launch: {e:#}"), true);
            }
        }
    }

    // -------------------------------------------------------------------------
    // Left Sidebar Navigation
    // -------------------------------------------------------------------------
    fn draw_sidebar(&mut self, ui: &mut Ui) {
        let s = strings(self.lang);
        let sys_badge = self.system_attention_count();
        let saves_badge = self.saves_attention_count();
        let update_tag = self.available_update_tag();
        let logs_badge = usize::from(update_tag.is_some());

        // Bottom-pinned utilities (Language + Fluxer Community + Version/Updates)
        egui::TopBottomPanel::bottom("legend_sidebar_footer")
            .frame(egui::Frame::new().fill(SIDEBAR_BG).inner_margin(Margin {
                left: 12,
                right: 12,
                top: 8,
                bottom: 12,
            }))
            .show_separator_line(false)
            .show_inside(ui, |ui| {
                // Compact 6-language selector
                ui.horizontal(|ui| {
                    ui.label(
                        egui::RichText::new(s.sidebar_language)
                            .size(11.0)
                            .color(TEXT_MUTED),
                    );
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        let sel_label = format!("{} · {}", self.lang.code(), self.lang.native_name());
                        egui::ComboBox::from_id_salt("sidebar_ui_lang")
                            .selected_text(
                                egui::RichText::new(sel_label).size(11.5).color(TEXT_PRIMARY),
                            )
                            .width(114.0)
                            .show_ui(ui, |ui| {
                                for lang in UiLang::ALL {
                                    let txt = format!("{} · {}", lang.code(), lang.native_name());
                                    if ui.selectable_label(self.lang == lang, txt).clicked()
                                        && self.lang != lang
                                    {
                                        self.lang = lang;
                                        self.cfg.ui_language = Some(lang);
                                        let _ = self.cfg.save(&self.cfg_path);
                                    }
                                }
                            });
                    });
                });

                ui.add_space(8.0);

                // Fluxer community button card
                let flux_rect_size = Vec2::new(ui.available_width(), 46.0);
                let (flux_rect, flux_resp) =
                    ui.allocate_exact_size(flux_rect_size, Sense::click());
                if ui.is_rect_visible(flux_rect) {
                    let p = ui.painter();
                    // Glass card with an indigo rim instead of a solid brand block.
                    let hovered = flux_resp.hovered();
                    p.rect_filled(
                        flux_rect,
                        CornerRadius::same(10),
                        if hovered { Color32::from_rgb(0x22, 0x26, 0x40) } else { PANEL_RAISED },
                    );
                    p.rect_stroke(
                        flux_rect,
                        CornerRadius::same(10),
                        Stroke::new(1.0_f32, if hovered { FLUXER_INDIGO_HOVER } else { FLUXER_INDIGO }),
                        StrokeKind::Inside,
                    );
                    let dot_c = Pos2::new(flux_rect.left() + 22.0, flux_rect.center().y);
                    p.circle_filled(dot_c, 11.0, FLUXER_INDIGO);
                    p.text(
                        dot_c,
                        egui::Align2::CENTER_CENTER,
                        "↗",
                        egui::FontId::proportional(13.0),
                        Color32::WHITE,
                    );
                    p.text(
                        Pos2::new(flux_rect.left() + 42.0, flux_rect.top() + 10.0),
                        egui::Align2::LEFT_TOP,
                        s.sidebar_join_fluxer,
                        egui::FontId::proportional(12.5),
                        Color32::WHITE,
                    );
                    p.text(
                        Pos2::new(flux_rect.left() + 42.0, flux_rect.top() + 26.0),
                        egui::Align2::LEFT_TOP,
                        s.sidebar_fluxer_sub,
                        egui::FontId::proportional(10.5),
                        TEXT_SECONDARY,
                    );
                }
                if flux_resp
                    .on_hover_cursor(egui::CursorIcon::PointingHand)
                    .on_hover_text(COMMUNITY_URL)
                    .clicked()
                {
                    open_with_shell(COMMUNITY_URL);
                }

                ui.add_space(8.0);

                // Version + Updates shortcut strip
                let ver_size = Vec2::new(ui.available_width(), 34.0);
                let (ver_rect, ver_resp) = ui.allocate_exact_size(ver_size, Sense::click());
                if ui.is_rect_visible(ver_rect) {
                    let p = ui.painter();
                    let has_upd = update_tag.is_some();
                    p.rect_filled(
                        ver_rect,
                        CornerRadius::same(7),
                        if ver_resp.hovered() {
                            PANEL_RAISED
                        } else {
                            PANEL_RECESSED
                        },
                    );
                    p.rect_stroke(
                        ver_rect,
                        CornerRadius::same(7),
                        Stroke::new(1.0_f32, if has_upd { AMIGA_AMBER } else { BEVEL_HIGHLIGHT }),
                        StrokeKind::Inside,
                    );
                    p.text(
                        Pos2::new(ver_rect.left() + 12.0, ver_rect.center().y),
                        egui::Align2::LEFT_CENTER,
                        format!("v{LEGEND_VERSION}"),
                        egui::FontId::monospace(11.5),
                        TEXT_PRIMARY,
                    );
                    let right_txt = match &update_tag {
                        Some(tag) => format!("{tag} ↗"),
                        None => s.sidebar_updates.to_owned(),
                    };
                    p.text(
                        Pos2::new(ver_rect.right() - 12.0, ver_rect.center().y),
                        egui::Align2::RIGHT_CENTER,
                        right_txt,
                        egui::FontId::proportional(11.5),
                        if has_upd { AMIGA_AMBER } else { TEXT_SECONDARY },
                    );
                }
                if ver_resp
                    .on_hover_cursor(egui::CursorIcon::PointingHand)
                    .clicked()
                {
                    self.tab = Tab::LogsUpdates;
                }
            });

        // Top brand lockup + navigation items
        egui::CentralPanel::default()
            .frame(egui::Frame::new().fill(SIDEBAR_BG).inner_margin(Margin {
                left: 12,
                right: 12,
                top: 18,
                bottom: 8,
            }))
            .show_inside(ui, |ui| {
                // Brand block: LEGEND with the Vice-sunset underline, quiet "by FAC" below
                ui.vertical(|ui| {
                    ui.horizontal(|ui| {
                        ui.add_space(6.0);
                        ui.label(
                            egui::RichText::new("LEGEND")
                                .size(24.0)
                                .strong()
                                .color(TEXT_PRIMARY),
                        );
                    });
                    let (line_rect, _) =
                        ui.allocate_exact_size(Vec2::new(ui.available_width(), 3.0), Sense::hover());
                    paint_sunset_line(
                        ui.painter(),
                        Rect::from_min_size(line_rect.min + Vec2::new(7.0, 0.0), Vec2::new(70.0, 3.0)),
                    );
                    ui.add_space(4.0);
                    ui.horizontal(|ui| {
                        ui.add_space(7.0);
                        ui.label(
                            egui::RichText::new(s.sidebar_by_fac)
                                .size(10.0)
                                .strong()
                                .color(TEXT_MUTED),
                        );
                    });
                });

                ui.add_space(18.0);
                ui.spacing_mut().item_spacing.y = 4.0;

                if sidebar_nav_item(ui, "▶", s.nav_play, self.tab == Tab::Play, None).clicked() {
                    self.tab = Tab::Play;
                }
                if sidebar_nav_item(ui, "◆", s.nav_graphics, self.tab == Tab::Graphics, None)
                    .clicked()
                {
                    self.tab = Tab::Graphics;
                }
                if sidebar_nav_item(
                    ui,
                    "▣",
                    s.nav_saves,
                    self.tab == Tab::Saves,
                    Some(saves_badge),
                )
                .clicked()
                {
                    self.tab = Tab::Saves;
                }
                if sidebar_nav_item(
                    ui,
                    "◉",
                    s.nav_system,
                    self.tab == Tab::System,
                    Some(sys_badge),
                )
                .clicked()
                {
                    self.tab = Tab::System;
                }
                if sidebar_nav_item(
                    ui,
                    "≡",
                    s.nav_logs_updates,
                    self.tab == Tab::LogsUpdates,
                    Some(logs_badge),
                )
                .clicked()
                {
                    self.tab = Tab::LogsUpdates;
                }
            });
    }

    // -------------------------------------------------------------------------
    // Persistent Bottom Play & Status Bar
    // -------------------------------------------------------------------------
    fn draw_bottom_bar(&mut self, ui: &mut Ui, ctx: &egui::Context) {
        let s = strings(self.lang);
        let can_launch = self.can_launch();

        ui.horizontal(|ui| {
            // Left: single status dot + human-readable status message
            let (dot_color, default_msg) = if self.status_is_error {
                (LED_ERR, self.status_line.clone())
            } else if self.probe_pending() {
                (LED_WARN, s.probe_checking.to_owned())
            } else if !self.status_line.is_empty() {
                (
                    if can_launch { LED_OK } else { LED_WARN },
                    self.status_line.clone(),
                )
            } else if !self.has_valid_game() {
                (LED_WARN, s.status_finish_setup.to_owned())
            } else if self.hw.missing_win10_agility_sdk() || self.hw.gpu_warning.is_some() {
                (LED_ERR, s.status_finish_setup.to_owned())
            } else {
                let preset_txt = self
                    .cfg
                    .active_preset
                    .filter(|p| p.available(&self.hw) && p.console(&self.hw) == self.cfg.console)
                    .map_or_else(|| format!("Custom ({})", self.cfg.console.label()), |p| p.title_for(&self.hw).to_owned());
                (
                    LED_OK,
                    format!(
                        "{} · {} · {} · {preset_txt}",
                        s.status_ready_prefix,
                        self.hw.short_gpu_label(),
                        self.gfx.effective_resolution(),
                    ),
                )
            };

            let (dot_rect, _) = ui.allocate_exact_size(Vec2::splat(14.0), Sense::hover());
            ui.painter().circle_filled(
                dot_rect.center(),
                5.0,
                Color32::from_rgba_unmultiplied(dot_color.r(), dot_color.g(), dot_color.b(), 60),
            );
            ui.painter().circle_filled(dot_rect.center(), 3.2, dot_color);

            let status_color = if self.status_is_error {
                LED_ERR
            } else {
                TEXT_SECONDARY
            };
            ui.add(
                egui::Label::new(
                    egui::RichText::new(&default_msg)
                        .size(12.0)
                        .color(status_color),
                )
                .truncate(),
            )
            .on_hover_text(&default_msg);

            // Right: quick-actions arrow ^ + primary orange Play button + optional Save button
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                ui.spacing_mut().item_spacing.x = 6.0;

                // Split quick-actions menu button `^`
                let menu_id = ui.make_persistent_id("play_quick_actions_popup");
                let menu_btn = ui
                    .add(
                        egui::Button::new(egui::RichText::new("▲").size(11.0).color(TEXT_SECONDARY))
                            .fill(PANEL_RAISED)
                            .stroke(Stroke::new(1.0_f32, INPUT_BORDER))
                            .corner_radius(CornerRadius::same(7))
                            .min_size(Vec2::new(34.0, 38.0)),
                    )
                    .on_hover_cursor(egui::CursorIcon::PointingHand);
                if menu_btn.clicked() {
                    ui.memory_mut(|m| m.toggle_popup(menu_id));
                }
                egui::popup::popup_above_or_below_widget(
                    ui,
                    menu_id,
                    &menu_btn,
                    egui::AboveOrBelow::Above,
                    egui::popup::PopupCloseBehavior::CloseOnClick,
                    |ui| {
                        ui.set_min_width(185.0);
                        let preview_running = self.preview_intro_active.load(Ordering::Relaxed);
                        if ui
                            .add_enabled(
                                !preview_running,
                                egui::Button::new(if preview_running {
                                    s.quick_c64_open
                                } else {
                                    s.quick_preview_c64
                                }),
                            )
                            .clicked()
                        {
                            spawn_preview_window(self.preview_intro_active.clone());
                        }
                        if ui.button(s.quick_rescan).clicked() {
                            self.start_probe(ctx);
                        }
                        if ui.button(s.quick_open_data).clicked() {
                            let data = self.cfg.resolved_data_dir();
                            let _ = std::fs::create_dir_all(&data);
                            open_with_shell(&data.to_string_lossy());
                        }
                        if ui.button(s.quick_open_logs).clicked() {
                            let logs = self.cfg.resolved_logs_dir();
                            let _ = std::fs::create_dir_all(&logs);
                            open_with_shell(&logs.to_string_lossy());
                        }
                    },
                );

                // Primary Legend Orange PLAY button
                let play_label = format!("▶  {}", s.btn_play);
                let cta = amber_cta_button(ui, &play_label, can_launch);
                if cta.clicked() && can_launch {
                    self.handle_launch_click(ctx);
                }
                if !can_launch {
                    let reason = if self.probe_pending() {
                        s.probe_checking
                    } else if self.hw.missing_win10_agility_sdk() {
                        "Place D3D12\\D3D12Core.dll (Agility SDK 1.620) beside Legend-FAC.exe (required on Windows 10)"
                    } else if let Some(message) = &self.hw.gpu_warning {
                        message.as_str()
                    } else {
                        s.setup_step1_desc
                    };
                    cta.on_hover_text(reason);
                }

                if self.dirty_settings && steel_button(ui, s.btn_save).clicked() {
                    let _ = self.save_all();
                }
            });
        });
    }

    // -------------------------------------------------------------------------
    // Page 1: PLAY (Guided Setup Wizard OR Ready Dashboard with 4 Presets + `?`)
    // -------------------------------------------------------------------------
    fn draw_play_tab(&mut self, ui: &mut Ui) {
        if !self.has_valid_game() {
            self.draw_setup_view(ui);
        } else {
            self.draw_ready_play_dashboard(ui);
        }
    }

    /// First-run setup: one centered column with a clear heading, the four
    /// steps, then presets and the active-setup overview.
    fn draw_setup_view(&mut self, ui: &mut Ui) {
        let avail = ui.available_width();
        let width = avail.min(900.0);
        let pad = ((avail - width) * 0.5).max(0.0);
        ui.horizontal_top(|ui| {
            ui.add_space(pad);
            ui.vertical(|ui| {
                ui.set_width(width);
                self.draw_setup_content(ui);
            });
        });
    }

    fn draw_setup_content(&mut self, ui: &mut Ui) {
        let s = strings(self.lang);
        ui.vertical_centered(|ui| {
            ui.label(
                egui::RichText::new(s.setup_title)
                    .size(22.0)
                    .strong()
                    .color(TEXT_PRIMARY),
            );
            let (line, _) = ui.allocate_exact_size(Vec2::new(96.0, 3.0), Sense::hover());
            paint_sunset_line(ui.painter(), line);
            ui.add_space(1.0);
            ui.label(
                egui::RichText::new(s.setup_subtitle)
                    .size(11.5)
                    .color(TEXT_SECONDARY),
            );
        });
        ui.add_space(4.0);

        if let Some(message) = &self.hw.gpu_warning {
            egui::ScrollArea::vertical()
                .id_salt("setup_gpu_preflight")
                .max_height(68.0)
                .show(ui, |ui| callout_banner(ui, LedStatus::Error, message));
            ui.add_space(4.0);
        }

        let mut pick_exe = false;
        let mut run_import = false;
        let mut goto_system = false;
        ui.scope(|ui| {

            // Step 1: Select game executable (active orange highlight)
            setup_step_row(
                ui,
                1,
                false,
                true,
                s.setup_step1_title,
                s.setup_step1_desc,
                |ui| {
                    if orange_button(ui, s.setup_step1_btn).clicked() {
                        pick_exe = true;
                    }
                },
            );
            ui.add_space(2.0);

            // Step 2: Legend Core found (green checkmark)
            let exe_display = self
                .cfg
                .resolved_runtime_exe()
                .map_or_else(|| "Legend-FAC.exe (built-in)".to_owned(), |p| p.display().to_string());
            setup_step_row(
                ui,
                2,
                true,
                false,
                s.setup_step2_title,
                &exe_display,
                |_ui| {},
            );
            ui.add_space(2.0);

            // Step 3: Import saves & settings (optional)
            setup_step_row(
                ui,
                3,
                false,
                false,
                s.setup_step3_title,
                s.setup_step3_desc,
                |ui| {
                    if steel_button(ui, s.setup_step3_btn).clicked() {
                        run_import = true;
                    }
                },
            );
            ui.add_space(2.0);

            // Step 4: Presets & shader prep note
            setup_step_row(
                ui,
                4,
                false,
                false,
                s.setup_step4_title,
                s.setup_step4_desc,
                |_ui| {},
            );

            // Subtle system status bar below steps (mirrors screenshot's NVIDIA profile bar)
            if self.hw.needs_nvidia_shader_heap_fix() || self.hw.missing_win10_agility_sdk() {
                ui.add_space(4.0);
                egui::Frame::new()
                    .fill(PANEL_RECESSED)
                    .corner_radius(CornerRadius::same(8))
                    .inner_margin(Margin::symmetric(12, 5))
                    .stroke(Stroke::new(1.0_f32, BEVEL_HIGHLIGHT))
                    .show(ui, |ui| {
                        ui.set_min_width(ui.available_width());
                        ui.horizontal(|ui| {
                            ui.label(egui::RichText::new("◉").size(13.0).color(AMIGA_AMBER));
                            let msg = if self.hw.missing_win10_agility_sdk() {
                                "Windows 10 requires D3D12\\D3D12Core.dll (Agility SDK 1.620) beside Legend-FAC.exe."
                            } else {
                                s.setup_nv_note
                            };
                            ui.add(
                                egui::Label::new(
                                    egui::RichText::new(msg).size(12.0).color(TEXT_SECONDARY),
                                )
                                .truncate(),
                            )
                            .on_hover_text(msg);
                            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                                if steel_button(ui, s.setup_check_btn).clicked() {
                                    goto_system = true;
                                }
                            });
                        });
                    });
            }
        });
        if pick_exe {
            self.pick_game_exe();
        }
        if run_import {
            self.pick_import_source();
        }
        if goto_system {
            self.tab = Tab::System;
        }

        ui.add_space(4.0);

        // Same presets and active-setup overview as the ready Play page.
        let pending = self.probe_pending();
        ui.columns(2, |cols| {
            cols[0].vertical(|ui| {
                if pending {
                    ui.disable();
                }
                self.draw_presets_card(ui);
            });
            cols[1].vertical(|ui| self.draw_summary_card(ui));
        });
    }

    fn draw_ready_play_dashboard(&mut self, ui: &mut Ui) {
        let s = strings(self.lang);

        // Top row: Page heading on left, verified read-only game exe chip on right
        ui.horizontal(|ui| {
            ui.vertical(|ui| {
                ui.label(
                    egui::RichText::new(s.play_title)
                        .size(21.0)
                        .strong()
                        .color(TEXT_PRIMARY),
                );
                ui.label(
                    egui::RichText::new(s.play_subtitle)
                        .size(12.0)
                        .color(TEXT_SECONDARY),
                );
            });
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                if steel_button(ui, s.play_change_btn).clicked() {
                    self.pick_game_exe();
                }
                let mut badge = egui::text::LayoutJob::default();
                badge.append(
                    "✓ ",
                    0.0,
                    egui::TextFormat::simple(egui::FontId::proportional(12.0), LED_OK),
                );
                badge.append(
                    s.play_game_verified,
                    0.0,
                    egui::TextFormat::simple(egui::FontId::proportional(11.5), TEXT_SECONDARY),
                );
                ui.add(
                    egui::Button::new(badge)
                        .sense(Sense::hover())
                        .fill(PANEL_RECESSED)
                        .stroke(Stroke::new(1.0_f32, BEVEL_HIGHLIGHT))
                        .corner_radius(CornerRadius::same(6))
                        .min_size(Vec2::new(0.0, 28.0))
                        .truncate(),
                )
                .on_hover_text(format!("{}\n{}", s.play_game_verified, self.cfg.game_exe));
            });
        });

        ui.add_space(10.0);

        // Hardware readiness pills
        ui.horizontal_wrapped(|ui| {
            ui.spacing_mut().item_spacing = Vec2::new(8.0, 6.0);
            if self.probe_pending() {
                led_pill(ui, "GPU", s.probe_checking, LedStatus::Info, None);
            } else {
                led_pill(
                    ui,
                    "GPU",
                    &self.hw.short_gpu_label(),
                    if self.hw.gpu_warning.is_some() {
                        LedStatus::Error
                    } else if self.hw.vram_bytes > 0 {
                        LedStatus::Ok
                    } else {
                        LedStatus::Warn
                    },
                    Some(self.hw.gpu_warning.as_deref().unwrap_or(&self.hw.gpu_name)),
                );
            }
            led_pill(
                ui,
                "RAM",
                &format!("{:.0} GB", self.hw.ram_gib()),
                if self.hw.ram_gib() >= 15.5 {
                    LedStatus::Ok
                } else {
                    LedStatus::Warn
                },
                Some("Installed physical system memory"),
            );
            let upscaler_label = match (
                self.hw.dlss_present,
                self.hw.dlss_fg_present,
                self.hw.fsr_present,
            ) {
                (true, true, true) => "DLSS + FG + FSR",
                (true, true, false) => "DLSS + FG",
                (true, false, true) => "DLSS + FSR",
                (true, false, false) => "DLSS",
                (false, _, true) => "FSR",
                (false, _, false) => "Built-in",
            };
            led_pill(
                ui,
                "Upscalers",
                upscaler_label,
                if self.hw.dlss_present || self.hw.fsr_present {
                    LedStatus::Ok
                } else {
                    LedStatus::Info
                },
                Some("Detected nvngx_dlss.dll, nvngx_dlssg.dll, and amd_fidelityfx_loader_dx12.dll"),
            );
            if let Some(nv_lbl) = self.hw.nvidia_shader_heap_label() {
                let needs_fix = self.hw.needs_nvidia_shader_heap_fix();
                led_pill(
                    ui,
                    "NV Heap",
                    &nv_lbl,
                    if needs_fix { LedStatus::Warn } else { LedStatus::Ok },
                    Some("NVIDIA Shader Heap · Legend-FAC.exe"),
                );
            }
            let warm = !should_show_cold_intro(&self.hw.cache, false);
            led_pill(
                ui,
                "Cache",
                if warm { "Warm · Direct" } else { "Cold · C64 Prestart" },
                if warm { LedStatus::Ok } else { LedStatus::Info },
                Some("Warm cache launches directly (0 ms delay). Cold cache shows the C64 prestart while compiling."),
            );
            if self.opti.present() {
                let o = opti_strings(self.lang);
                let (value, status) = match (self.opti.state, self.opti.optifg_on) {
                    (OptiState::Active, true) => (format!("{} · OptiFG", o.state_active), LedStatus::Ok),
                    (OptiState::Active, false) => (o.state_active.to_owned(), LedStatus::Ok),
                    _ => (o.state_parked.to_owned(), LedStatus::Info),
                };
                led_pill(
                    ui,
                    "OptiScaler",
                    &value,
                    if self.opti.conflict_count() > 0 { LedStatus::Warn } else { status },
                    Some("Graphics → OptiScaler"),
                );
            }
        });

        ui.add_space(10.0);

        if let Some(message) = &self.hw.gpu_warning {
            egui::ScrollArea::vertical()
                .id_salt("gpu_preflight")
                .max_height(96.0)
                .show(ui, |ui| callout_banner(ui, LedStatus::Error, message));
            ui.add_space(8.0);
        }
        if self.draw_missing_dlss(ui) {
            ui.add_space(8.0);
        }

        // Two-column dashboard: Left = 4 Presets + optional attention banner; Right = Active Setup
        let pending = self.probe_pending();
        ui.columns(2, |cols| {
            cols[0].vertical(|ui| {
                // Presets and repairs wait for the hardware check.
                if pending {
                    ui.disable();
                }
                self.draw_presets_card(ui);

                if self.hw.missing_win10_agility_sdk() {
                    ui.add_space(8.0);
                    callout_banner(
                        ui,
                        LedStatus::Error,
                        "Windows 10 requires D3D12\\D3D12Core.dll (Agility SDK 1.620) beside Legend-FAC.exe.",
                    );
                } else if self.hw.needs_nvidia_shader_heap_fix() {
                    ui.add_space(8.0);
                    workbench_card(ui, |ui| {
                        ui.horizontal(|ui| {
                            ui.vertical(|ui| {
                                ui.label(
                                    egui::RichText::new("NVIDIA Shader Heap")
                                        .size(12.5)
                                        .strong()
                                        .color(LED_WARN),
                                );
                                ui.label(
                                    egui::RichText::new(s.heap_required)
                                        .size(11.0)
                                        .color(TEXT_SECONDARY),
                                );
                            });
                            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                                if orange_button(ui, "2048 MiB").clicked() {
                                    let _ = self.apply_nv_heap_fix_now();
                                }
                            });
                        });
                    });
                } else if self.settings_audit.needs_attention() && !self.settings_audit_dismissed {
                    ui.add_space(8.0);
                    workbench_card(ui, |ui| {
                        ui.horizontal(|ui| {
                            ui.label(
                                egui::RichText::new("settings.ini")
                                    .size(12.5)
                                    .strong()
                                    .color(LED_WARN),
                            );
                            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                                if steel_button(ui, s.saves_ignore_btn).clicked() {
                                    self.settings_audit_dismissed = true;
                                }
                                if orange_button(ui, s.saves_clean_btn).clicked() {
                                    self.cleanup_dialog = Some(SettingsCleanupDialog::Review);
                                }
                            });
                        });
                        let summary = self.settings_audit.short_summary();
                        ui.add(
                            egui::Label::new(
                                egui::RichText::new(&summary)
                                    .size(11.0)
                                    .color(TEXT_SECONDARY),
                            )
                            .truncate(),
                        )
                        .on_hover_text(summary);
                    });
                } else if native_4k_ultra_pool_warning(&self.gfx, &self.ini, self.cfg.console, self.hw.vram_bytes) {
                    ui.add_space(8.0);
                    callout_banner(
                        ui,
                        LedStatus::Warn,
                        "Native 4K + Ultra overrides can exceed the 2,048 MiB render-target pool. Use DLSS/FSR Ultra Quality for 4K output.",
                    );
                }
            });

            cols[1].vertical(|ui| self.draw_summary_card(ui));
        });
    }

    /// The warning which of NVIDIA's files are missing for this card, with the button to their
    /// installation; whether there was one. None where the card can't use them.
    fn draw_missing_dlss(&mut self, ui: &mut Ui) -> bool {
        let missing = dlss_install::missing(&self.hw);
        if missing.is_empty() {
            return false;
        }
        let t = dlss_strings(self.lang);
        let names: Vec<String> = missing.iter().map(|l| format!("{} ({})", l.title, l.name)).collect();
        let text = format!("{}: {}. {}", t.missing_for_card, names.join(", "), t.not_included);
        if callout_with_button(ui, LedStatus::Warn, &text, t.install_now) {
            self.open_dlss_popup();
        }
        true
    }

    /// The upscaler the next start takes, with Ray Reconstruction where it is switched on.
    fn upscaler_summary(&self) -> String {
        let upscaler = format!("{} ({})", self.gfx.upscaler, self.gfx.upscaler_mode);
        if !self.cfg.ray_reconstruction {
            return upscaler;
        }
        let r = rr_strings(self.lang);
        match ray_reconstruction::state(&self.hw, &self.gfx) {
            RrState::Ready => format!("{upscaler} · Ray Reconstruction"),
            RrState::FileMissing => format!("{upscaler} · Ray Reconstruction: {}", r.summary_missing),
            RrState::NeedsRtx | RrState::NeedsDlss => upscaler,
        }
    }

    /// "Active setup" overview card (Play page and first-run setup).
    fn draw_summary_card(&mut self, ui: &mut Ui) {
        let s = strings(self.lang);
                workbench_card(ui, |ui| {
                    section_heading(ui, s.summary_heading);
                    egui::Grid::new("play_summary_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(14.0, 6.0))
                        .show(ui, |ui| {
                            summary_line(
                                ui,
                                "Profile & Display",
                                &format!(
                                    "{} · {} · {}",
                                    self.cfg.console.label(),
                                    self.cfg.display_mode.label(),
                                    presentation_label(
                                        self.cfg.allow_tearing,
                                        &self.gfx.frame_generation
                                    )
                                ),
                            );
                            summary_line(ui, "Resolution", self.gfx.effective_resolution());
                            summary_line(
                                ui,
                                "Upscaler",
                                &self.upscaler_summary(),
                            );
                            summary_line(
                                ui,
                                "Frame Rate Cap",
                                if self.cfg.frame_rate_cap == "1000" {
                                    "Unlimited (1000)"
                                } else {
                                    &self.cfg.frame_rate_cap
                                },
                            );
                            summary_line(
                                ui,
                                "Frame Generation",
                                &format!(
                                    "{} ({})",
                                    self.gfx.frame_generation, self.gfx.frame_generator
                                ),
                            );
                            summary_line(
                                ui,
                                "Texture VRAM Cap",
                                &self.cfg.max_texture_dim.summary_label(self.hw.vram_gib()),
                            );
                            let audio_summary = match self.gfx.audio_buffer.as_str() {
                                "low" => "Low (21 ms · Stock)".to_owned(),
                                "normal" => "Normal (43 ms)".to_owned(),
                                "high" => "High (85 ms · Anti-Crackle)".to_owned(),
                                "safe" => "Safe (128 ms · Low-Spec)".to_owned(),
                                _ => {
                                    let auto_ms = if self.hw.ram_bytes > 0
                                        && self.hw.ram_bytes <= 18 * 1024 * 1024 * 1024
                                    {
                                        "85 ms"
                                    } else {
                                        "43 ms"
                                    };
                                    format!("Auto ({auto_ms} · Pro Audio)")
                                }
                            };
                            summary_line(ui, "Audio Buffer", &audio_summary);
                            summary_line(
                                ui,
                                "Stability Guard",
                                if native_4k_ultra_pool_warning(&self.gfx, &self.ini, self.cfg.console, self.hw.vram_bytes) {
                                    "Warning · Native 4K + Ultra can exceed 2 GiB pool"
                                } else if self.settings_audit.needs_attention()
                                    && !self.settings_audit_dismissed
                                {
                                    "Warning · Clean settings.ini recommended"
                                } else if self.hw.needs_nvidia_shader_heap_fix() {
                                    s.heap_required
                                } else {
                                    "Protected · Auto VRAM & Safe Commit"
                                },
                            );
                            summary_line(
                                ui,
                                "Cache Footprint",
                                &format!(
                                    "{} (Shaders: {}, Pipelines: {})",
                                    format_bytes(self.hw.cache.total_bytes()),
                                    format_bytes(self.hw.cache.shaders_bytes),
                                    format_bytes(self.hw.cache.pipelines_bytes),
                                ),
                            );
                            let launch_mode = if self.hw.cache.needs_shader_prewarm() {
                                "Cold Cache → C64 Shader Prewarm → Auto-Launch"
                            } else if should_show_cold_intro(&self.hw.cache, false) {
                                "Pipeline Warm → C64 Intro → Auto-Launch"
                            } else {
                                "Warm Cache → Direct Launch (0 ms delay)"
                            };
                            summary_line(ui, "Startup Mode", launch_mode);
                        });
                });
    }

    fn draw_presets_card(&mut self, ui: &mut Ui) {
        let s = strings(self.lang);
        let mut chosen: Option<HardwarePreset> = None;
        let mut toggled_help: Option<HardwarePreset> = None;

        workbench_card(ui, |ui| {
            section_heading(ui, s.presets_heading);
            ui.label(
                egui::RichText::new(s.presets_hint)
                    .size(11.0)
                    .color(TEXT_MUTED),
            );
            ui.add_space(6.0);

            ui.spacing_mut().item_spacing.y = 4.0;
            if self.keeps_original_profile() {
                ui.label(self.lang.original_small_card().1);
                return;
            }
            for preset in HardwarePreset::QUICK {
                if !preset.available(&self.hw) {
                    if preset == HardwarePreset::HighQualitySeriesX1440p && self.guard_may_judge()
                        && self.hw.vram_bytes != 0
                    {
                        let label = crate::i18n::series_limit(self.lang, self.hw.is_low_vram_gpu());
                        ui.add_enabled(false, egui::Label::new(label).wrap());
                    }
                    continue;
                }
                let is_active = self.cfg.active_preset == Some(preset)
                    && preset.console(&self.hw) == self.cfg.console;
                let help_open = self.preset_help == Some(preset);
                let (fill, stroke_col) = if is_active {
                    (LEGEND_ORANGE_SOFT, AMIGA_AMBER)
                } else {
                    (PANEL_RAISED, BEVEL_HIGHLIGHT)
                };
                egui::Frame::new()
                    .fill(fill)
                    .corner_radius(CornerRadius::same(7))
                    .inner_margin(Margin::symmetric(10, 4))
                    .stroke(Stroke::new(if is_active { 1.3_f32 } else { 1.0_f32 }, stroke_col))
                    .show(ui, |ui| {
                        ui.set_min_width(ui.available_width());
                        ui.spacing_mut().item_spacing.y = 0.0;
                        ui.horizontal(|ui| {
                            let color = if is_active { AMIGA_AMBER_HOVER } else { TEXT_PRIMARY };
                            ui.label(egui::RichText::new(preset.title_for(&self.hw)).size(12.5).strong().color(color));
                            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                                ui.spacing_mut().item_spacing.x = 5.0;
                                if help_icon_button(ui, help_open, s.help_tooltip).clicked() {
                                    toggled_help = Some(preset);
                                }
                                let (label, color, fill, border) = if is_active {
                                    (s.badge_active, TEXT_DARK, AMIGA_AMBER, AMIGA_AMBER_HOVER)
                                } else {
                                    (s.btn_apply, TEXT_PRIMARY, PANEL_RECESSED, INPUT_BORDER)
                                };
                                let btn = ui
                                    .add(
                                        egui::Button::new(egui::RichText::new(label).size(11.5).strong().color(color))
                                            .fill(fill)
                                            .stroke(Stroke::new(1.0_f32, border))
                                            .corner_radius(CornerRadius::same(5))
                                            .min_size(Vec2::new(76.0, 20.0)),
                                    )
                                    .on_hover_cursor(egui::CursorIcon::PointingHand);
                                if btn.clicked() {
                                    chosen = Some(preset);
                                }
                            });
                        });
                        let console = preset.console(&self.hw).label();
                        let subtitle = format!("{console} · {}", preset_subtitle(preset, self.lang));
                        ui.add(
                            egui::Label::new(egui::RichText::new(&subtitle).size(11.0).color(TEXT_SECONDARY)).truncate(),
                        )
                        .on_hover_text(subtitle);
                    });
            }
        });

        if let Some(preset) = chosen {
            self.apply_selected_preset(preset);
        }
        if let Some(preset) = toggled_help {
            self.preset_help = if self.preset_help == Some(preset) {
                None
            } else {
                Some(preset)
            };
        }
    }

    // -------------------------------------------------------------------------
    // Page 2: GRAPHICS
    // -------------------------------------------------------------------------
    fn draw_graphics_tab(&mut self, ui: &mut Ui) {
        let s = strings(self.lang);
        page_header(ui, s.gfx_title, s.gfx_subtitle);

        // Two views on the Graphics page: the settings, and upscaler libraries + OptiScaler.
        let o = opti_strings(self.lang);
        ui.horizontal(|ui| {
            if segment_button(ui, o.tab_settings, self.gfx_view == GfxView::Settings).clicked() {
                self.gfx_view = GfxView::Settings;
            }
            let conflicts = self.opti.conflict_count();
            let label = if conflicts > 0 {
                format!("{} ({conflicts})", o.tab_upscalers)
            } else {
                o.tab_upscalers.to_owned()
            };
            if segment_button(ui, &label, self.gfx_view == GfxView::Upscalers).clicked() {
                self.gfx_view = GfxView::Upscalers;
            }
        });
        ui.add_space(6.0);
        // What the card can take, and what is there for it, is known once the hardware check is back.
        if self.probe_pending() {
            ui.disable();
        }
        if self.gfx_view == GfxView::Upscalers {
            ui.columns(2, |cols| {
                cols[0].vertical(|ui| {
                    self.draw_libs_card(ui);
                    ui.add_space(6.0);
                    self.draw_ray_reconstruction_card(ui);
                });
                cols[1].vertical(|ui| self.draw_optiscaler_card(ui));
            });
            return;
        }

        let mut changed = false;

        ui.columns(2, |cols| {
            cols[0].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, s.gfx_sec_display);
                    egui::Grid::new("gfx_display_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(12.0, FORM_ROW_SPACING))
                        .show(ui, |ui| {
                            ui.label(
                                egui::RichText::new("Console Profile")
                                    .size(12.0)
                                    .strong()
                                    .color(TEXT_PRIMARY),
                            )
                            .on_hover_text("Passed via --console");
                            if self.hw.is_low_vram_gpu() {
                                let (label, warning) = self.lang.original_small_card();
                                let original = self.cfg.original_on_small_card;
                                ui.horizontal(|ui| {
                                    let safe = segment_button(ui, "Series S", !original).clicked();
                                    let full = segment_button(ui, label, original).on_hover_text(warning).clicked();
                                    ui.colored_label(AMIGA_AMBER, "⚠ VRAM").on_hover_text(warning);
                                    if (safe && original) || (full && !original) {
                                        crate::settings_ini::select_small_card_profile(
                                            full, &self.hw, &mut self.cfg, &mut self.gfx,
                                        );
                                        changed = true;
                                    }
                                });
                            } else {
                                ui.horizontal(|ui| {
                                    if segment_button(
                                        ui,
                                        "Series X",
                                        self.cfg.console == ConsoleProfile::SeriesX,
                                    )
                                    .clicked()
                                    {
                                        self.cfg.console = ConsoleProfile::SeriesX;
                                        changed = true;
                                    }
                                    if segment_button(
                                        ui,
                                        "Series S",
                                        self.cfg.console == ConsoleProfile::SeriesS,
                                    )
                                    .clicked()
                                    {
                                        self.cfg.console = ConsoleProfile::SeriesS;
                                        changed = true;
                                    }
                                });
                            }
                            ui.end_row();

                            ui.label(
                                egui::RichText::new("Display Mode")
                                    .size(12.0)
                                    .strong()
                                    .color(TEXT_PRIMARY),
                            )
                            .on_hover_text("Borderless Fullscreen fills the monitor cleanly (Alt+Enter toggles live)");
                            ui.horizontal(|ui| {
                                if segment_button(
                                    ui,
                                    "Borderless",
                                    self.cfg.display_mode == DisplayMode::Borderless,
                                )
                                .clicked()
                                {
                                    self.cfg.display_mode = DisplayMode::Borderless;
                                    changed = true;
                                }
                                if segment_button(
                                    ui,
                                    "Windowed",
                                    self.cfg.display_mode == DisplayMode::Windowed,
                                )
                                .clicked()
                                {
                                    self.cfg.display_mode = DisplayMode::Windowed;
                                    changed = true;
                                }
                            });
                            ui.end_row();

                            let original = self.keeps_original_profile();
                            let res_choices = if original {
                                crate::settings_ini::RESOLUTION_CHOICES.to_vec()
                            } else {
                                safe_resolution_choices(&self.hw, self.cfg.unlock_1440p_low_vram)
                            };
                            changed |= combo_row(
                                ui,
                                "gfx_resolution",
                                "Output Resolution",
                                "Output resolution",
                                &mut self.gfx.resolution,
                                &res_choices,
                            );
                            if self.hw.is_low_vram_gpu() {
                                if !original {
                                    changed |= self.draw_low_vram_1440p_row(ui);
                                }
                            } else {
                                changed |= self.draw_ultrawide_row(ui);
                            }

                            let upscaler_choices = safe_upscaler_choices(&self.hw);
                            changed |= combo_row(
                                ui,
                                "gfx_upscaler",
                                "Upscaler",
                                "Automatically filtered to upscalers supported on your GPU",
                                &mut self.gfx.upscaler,
                                &upscaler_choices,
                            );
                            if dlss_install::SUPER_RESOLUTION.missing(&self.hw) {
                                let t = dlss_strings(self.lang);
                                let tip = format!("{}: {}. {}", t.missing_for_card, dlss_install::SUPER_RESOLUTION.name, t.not_included);
                                led_pill(ui, "DLSS", t.missing, LedStatus::Warn, Some(&tip));
                                if orange_row_button(ui, t.install_now).on_hover_text(tip).clicked() {
                                    self.open_dlss_popup();
                                }
                                ui.end_row();
                            }

                            let mode_choices = if original {
                                crate::settings_ini::UPSCALER_MODE_CHOICES.to_vec()
                            } else {
                                safe_upscaler_mode_choices(&self.hw)
                            };
                            changed |= combo_row(
                                ui,
                                "gfx_upscaler_mode",
                                "Upscaler Mode",
                                "Internal render scale ratio while upscaling",
                                &mut self.gfx.upscaler_mode,
                                &mode_choices,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_sharpening",
                                "Upscaler Sharpening",
                                "FSR RCAS / NVIDIA Image Scaling sharpness",
                                &mut self.gfx.upscaler_sharpening,
                                SHARPENING_CHOICES,
                            );
                            if self.hw.gpu_vendor == GpuVendor::Nvidia && self.hw.dlss_present {
                                let mut preset_str = self.cfg.dlss_preset.as_choice().to_owned();
                                const DLSS_PRESET_CHOICES: &[(&str, &str)] = &[
                                    ("auto", "Auto (NVIDIA Default: K Quality/DLAA, M Perf, L Ultra Perf)"),
                                    ("k", "Preset K (Transformer Gen 1 — Fastest Quality/DLAA)"),
                                    ("m", "Preset M (Transformer Gen 2 — Heavier)"),
                                    ("l", "Preset L (Ultra Performance)"),
                                ];
                                if combo_row(
                                    ui,
                                    "gfx_dlss_preset",
                                    "DLSS Render Preset",
                                    "Auto uses NVIDIA's per-mode official default",
                                    &mut preset_str,
                                    DLSS_PRESET_CHOICES,
                                ) {
                                    self.cfg.dlss_preset = DlssPreset::from_choice(&preset_str);
                                    changed = true;
                                }
                            }
                        });
                });

                ui.add_space(6.0);

                workbench_card(ui, |ui| {
                    section_heading(ui, s.gfx_sec_pacing);
                    egui::Grid::new("gfx_pacing_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(12.0, FORM_ROW_SPACING))
                        .show(ui, |ui| {
                            changed |= combo_row(
                                ui,
                                "gfx_fps_cap",
                                "Frame Rate Cap",
                                "Passed cleanly via LARP_FRAME_RATE (auto-matched to monitor Hz)",
                                &mut self.cfg.frame_rate_cap,
                                FRAME_RATE_CHOICES,
                            );
                            let tearing_tip = "Tear-Free (default) holds presents to the monitor's refresh: no tearing. \
                                Allow Tearing presents at once: lowest latency and required for G-SYNC / FreeSync (VRR). \
                                Frame generation always keeps tearing allowed.";
                            ui.label(
                                egui::RichText::new("Presentation")
                                    .size(12.0)
                                    .strong()
                                    .color(TEXT_PRIMARY),
                            )
                            .on_hover_text(tearing_tip);
                            ui.horizontal(|ui| {
                                if segment_button(ui, "Tear-Free", !self.cfg.allow_tearing)
                                    .on_hover_text(tearing_tip)
                                    .clicked()
                                {
                                    self.cfg.allow_tearing = false;
                                    changed = true;
                                }
                                if segment_button(ui, "VRR / Tear", self.cfg.allow_tearing)
                                    .on_hover_text(tearing_tip)
                                    .clicked()
                                {
                                    self.cfg.allow_tearing = true;
                                    changed = true;
                                }
                                if frame_generation_active(&self.gfx.frame_generation) {
                                    ui.label(
                                        egui::RichText::new("FG: on")
                                            .size(10.5)
                                            .color(TEXT_MUTED),
                                    )
                                    .on_hover_text(tearing_tip);
                                }
                            });
                            ui.end_row();
                            if self.hw.gpu_vendor == GpuVendor::Nvidia {
                                changed |= combo_row(
                                    ui,
                                    "gfx_reflex",
                                    "NVIDIA Reflex",
                                    "Reduces render queue latency (NVIDIA GPUs)",
                                    &mut self.gfx.reflex,
                                    REFLEX_CHOICES,
                                );
                            }
                            let fg_factor_choices =
                                safe_frame_generation_choices(&self.hw, &self.gfx.frame_generator);
                            let fg_hint = if self.hw.is_nvidia_blackwell() {
                                "Requires an active upscaler. 3x / 4x DLSS Multi Frame Generation on RTX 50 Blackwell (> 8 GB VRAM)."
                            } else {
                                "Stable 2x frame generation or Off (requires an active upscaler)."
                            };
                            changed |= combo_row(
                                ui,
                                "gfx_fg",
                                "Frame Generation",
                                fg_hint,
                                &mut self.gfx.frame_generation,
                                &fg_factor_choices,
                            );
                            let fg_choices = safe_frame_generator_choices(&self.hw);
                            changed |= combo_row(
                                ui,
                                "gfx_fg_gen",
                                "FG Backend",
                                "Automatically filtered to backends available on your GPU",
                                &mut self.gfx.frame_generator,
                                &fg_choices,
                            );
                            if self.hw.gpu_vendor == GpuVendor::Nvidia
                                && (self.hw.dlss_fg_present || self.hw.streamline_present)
                            {
                                let mut sl_str = self.cfg.dlss_fg_backend.as_choice().to_owned();
                                const DLSS_FG_BACKEND_CHOICES: &[(&str, &str)] = &[
                                    ("auto", "Auto (Official Streamline SDK when present)"),
                                    ("streamline", "NVIDIA Streamline SDK (Official, 2-Buf + HUDLess)"),
                                    ("ngx", "Direct NGX (Fallback CPU Pacer)"),
                                ];
                                if combo_row(
                                    ui,
                                    "gfx_dlss_fg_backend",
                                    "DLSS-G Transport",
                                    "Uses NVIDIA's official Streamline proxy swapchain when streamline\\ DLLs are installed",
                                    &mut sl_str,
                                    DLSS_FG_BACKEND_CHOICES,
                                ) {
                                    self.cfg.dlss_fg_backend = DlssFgBackend::from_choice(&sl_str);
                                    changed = true;
                                }
                            }
                        });
                });
            });

            cols[1].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, s.gfx_sec_quality);
                    egui::Grid::new("gfx_visuals_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(12.0, FORM_ROW_SPACING))
                        .show(ui, |ui| {
                            changed |= combo_row(
                                ui,
                                "gfx_tex_detail",
                                "Texture Detail",
                                "Mip drop level for streamed textures (saves VRAM)",
                                &mut self.gfx.texture_detail,
                                TEXTURE_DETAIL_CHOICES,
                            );
                            {
                                let mut max_dim_str =
                                    self.cfg.max_texture_dim.as_choice().to_owned();
                                const MAX_DIM_CHOICES: &[(&str, &str)] = &[
                                    ("auto", "Auto (<=6GB:512 / <=10GB:1024 / >10GB:Off)"),
                                    ("off", "Off (Full Quality)"),
                                    ("1024", "1024 px (6–8 GB VRAM — Mip-Skip)"),
                                    ("512", "512 px (4–6 GB VRAM — Ultra-Low)"),
                                ];
                                if combo_row(
                                    ui,
                                    "gfx_max_tex_dim",
                                    "Max Texture Size",
                                    "Zero-cost mip-skip cap for BCn 2D world textures on <= 10 GB VRAM",
                                    &mut max_dim_str,
                                    MAX_DIM_CHOICES,
                                ) {
                                    self.cfg.max_texture_dim =
                                        crate::config::MaxTextureDim::from_choice(&max_dim_str);
                                    changed = true;
                                }
                            }
                            changed |= combo_row(
                                ui,
                                "gfx_motion_blur",
                                "Motion Blur",
                                "Title camera & object motion blur",
                                &mut self.gfx.motion_blur,
                                SWITCH_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_language",
                                "F10 Overlay Lang",
                                "Language for in-game F10 overlay and advisor",
                                &mut self.gfx.language,
                                LANGUAGE_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_first_person",
                                "First-Person View",
                                "Enables first-person camera mode (also F7 in-game)",
                                &mut self.gfx.first_person,
                                SWITCH_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_exposure",
                                "Exposure (EV)",
                                "Live brightness offset (-2.0 to +2.0 EV)",
                                &mut self.gfx.exposure,
                                EXPOSURE_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_hud_scale",
                                "HUD Scale",
                                "Radar/HUD scale anchored bottom-left",
                                &mut self.gfx.hud_scale,
                                HUD_SCALE_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_hud_placement",
                                "HUD Placement",
                                "Ultrawide radar alignment",
                                &mut self.gfx.hud_placement,
                                HUD_PLACEMENT_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_audio_buffer",
                                "Audio Buffer",
                                "Increase to High (85 ms) or Safe (128 ms) if you hear audio crackle",
                                &mut self.gfx.audio_buffer,
                                AUDIO_BUFFER_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_audio_reverb",
                                "Audio Reverb",
                                "Optional CPU reverb bypass",
                                &mut self.gfx.audio_reverb,
                                AUDIO_REVERB_CHOICES,
                            );
                        });
                    ui.add_space(4.0);
                    ui.horizontal_wrapped(|ui| {
                        changed |= ui
                            .checkbox(&mut self.cfg.hdr10, "HDR10")
                            .on_hover_text("Enable HDR in Windows display settings first.")
                            .changed();
                        changed |= ui
                            .add_enabled(
                                self.cfg.hdr10,
                                egui::DragValue::new(&mut self.cfg.hdr_paper_white_nits)
                                    .range(crate::config::PAPER_WHITE_RANGE)
                                    .prefix("Paper white ")
                                    .suffix(" nits"),
                            )
                            .on_hover_text("SDR interface brightness in HDR10 (80–500 nits).")
                            .changed();
                        changed |= ui
                            .checkbox(&mut self.cfg.skip_game_intro, "Skip Game Intro")
                            .on_hover_text("Skip the 4K opening intro movie.")
                            .changed();
                    });
                    changed |= ui
                        .checkbox(
                            &mut self.cfg.disable_dof,
                            "Disable Depth of Field (Sharper Distance)",
                        )
                        .on_hover_text(
                            "Keep the camera in focus at all distances, including cinematic scenes.",
                        )
                        .changed();
                });
            });
        });

        // Full-width action bar below both columns so all 4 buttons stay on
        // one visible row in all 6 languages under Windows Segoe UI metrics.
        ui.add_space(6.0);
        ui.horizontal_wrapped(|ui| {
            let target = format!("Target: {}", self.ini_path.display());
            let reset = ui.add_enabled_ui(!self.keeps_original_profile(), |ui| {
                steel_button(ui, s.gfx_reset_auto).on_hover_text(&target).clicked()
            });
            if reset.inner {
                self.apply_selected_preset(HardwarePreset::AutoRecommended);
            }
            if steel_button(ui, s.gfx_reload)
                .on_hover_text(&target)
                .clicked()
            {
                self.reload_ini_from_disk();
            }
            let share = share_strings(self.lang);
            ui.menu_button(share.menu, |ui| {
                if ui.button(share.export).clicked() {
                    ui.close_menu();
                    self.share_preset(false);
                }
                if ui
                    .add_enabled(!self.dirty_settings, egui::Button::new(share.import))
                    .on_hover_text(share.import_tip)
                    .clicked()
                {
                    ui.close_menu();
                    self.share_preset(true);
                }
            });
            if steel_button(ui, s.gfx_save_ini)
                .on_hover_text(&target)
                .clicked()
                && self.save_all()
            {
                self.set_status(format!("Saved {}", self.ini_path.display()), false);
            }
        });

        if changed {
            self.dirty_settings = true;
            self.cfg.active_preset = None;
            let _ = self.save_all();
        }
    }

    /// Exports or imports a shareable settings preset (Q01): Legend or LarpCity
    /// format, validated keys only, VRAM guard for small cards, verified backups.
    fn share_preset(&mut self, import: bool) {
        use larp_hle::settings::presets;
        let dialog = rfd::FileDialog::new().add_filter("Settings preset", &["ini"]);
        let selected = if import {
            dialog.set_title("Import Legend or LarpCity preset").pick_file()
        } else {
            dialog.set_file_name(presets::EXPORT_NAME).save_file()
        };
        let Some(path) = selected else { return };
        self.share_preset_at(&path, import);
    }

    /// Runs the file-backed export or import for `path` without opening an OS dialog.
    fn share_preset_at(&mut self, path: &Path, import: bool) {
        use larp_hle::settings::presets;
        // The import's VRAM guard needs the card.
        if import && self.probe_pending() {
            return;
        }
        let settings = self.cfg.resolved_settings_ini();
        let controls = self.cfg.resolved_controls_ini();
        let targets = ImportTargets::for_config(&self.cfg);
        for dest in if import {
            vec![settings.as_path(), controls.as_path()]
        } else {
            vec![path]
        } {
            if let Err(e) = crate::importer::refuse_protected(dest, &targets) {
                self.set_status(e.to_string(), true);
                return;
            }
        }
        if import {
            match presets::import_preset(path, &settings, &controls, self.hw.vram_bytes) {
                Ok(r) => {
                    let mut cfg_save_err: Option<String> = None;
                    if r.applied > 0 {
                        // The imported settings are no preset's: the preset, and its wait for
                        // DLSS, end before the files are looked at again. Else a look that finds
                        // DLSS arrived meanwhile ends the wait and sets the preset's DLSS over an
                        // imported FSR. Persisted to legend-launcher.json without rewriting the
                        // freshly imported settings.ini / controls.ini.
                        let had_preset = self.cfg.active_preset.take().is_some();
                        let waited = std::mem::take(&mut self.cfg.preset_waits_for_dlss);
                        if (had_preset || waited)
                            && let Err(e) = self.cfg.save(&self.cfg_path)
                        {
                            cfg_save_err = Some(e.to_string());
                        }
                        self.reload_ini_from_disk();
                    }
                    if let Some(err) = cfg_save_err {
                        self.set_status(
                            format!(
                                "Preset: {} applied, {} skipped (VRAM guard: {}), {} unknown — but saving launcher state failed: {err}",
                                r.applied, r.skipped, r.guarded, r.ignored
                            ),
                            true,
                        );
                    } else {
                        self.set_status(
                            format!(
                                "Preset: {} applied, {} skipped (VRAM guard: {}), {} unknown. Backups beside settings.ini.",
                                r.applied, r.skipped, r.guarded, r.ignored
                            ),
                            r.guarded > 0 || r.applied == 0,
                        );
                    }
                }
                Err(e) => self.set_status(format!("Preset import failed: {e}"), true),
            }
        } else {
            let mut ini = self.ini.clone();
            self.gfx.apply_to_ini(&mut ini);
            match presets::export_preset(path, &settings, &controls, &ini.to_text()) {
                Ok(()) => self.set_status(format!("Preset saved to {}", path.display()), false),
                Err(e) => self.set_status(format!("Preset export failed: {e}"), true),
            }
        }
    }

    /// Detected NVIDIA DLSS / Streamline / AMD FSR libraries.
    fn draw_libs_card(&mut self, ui: &mut Ui) {
        let s = strings(self.lang);
        workbench_card(ui, |ui| {
                    section_heading(ui, s.gfx_sec_libs);
                    ui.horizontal_wrapped(|ui| {
                        led_pill(
                            ui,
                            "DLSS SR",
                            if self.hw.dlss_present { "Found" } else { "Missing" },
                            if self.hw.dlss_present { LedStatus::Ok } else { LedStatus::Warn },
                            Some("nvngx_dlss.dll (NVIDIA DLSS Super Resolution)"),
                        );
                        // Frame Generation is none for RTX 20 and 30, so nothing is missing there.
                        let (fg_label, fg_status) = match (self.hw.dlss_fg_present, self.hw.nvidia_arch()) {
                            (true, _) => ("Found", LedStatus::Ok),
                            (false, NvidiaArch::AmpereTuring) => ("RTX 40/50", LedStatus::Info),
                            (false, _) => ("Missing", LedStatus::Warn),
                        };
                        led_pill(
                            ui,
                            "DLSS FG",
                            fg_label,
                            fg_status,
                            Some("nvngx_dlssg.dll (NVIDIA DLSS Frame Generation)"),
                        );
                        let (rr_label, rr_status) = match (self.hw.dlss_rr_present, self.hw.nvidia_arch()) {
                            (true, _) => ("Found", LedStatus::Ok),
                            (false, NvidiaArch::Other) => ("Optional", LedStatus::Info),
                            (false, _) => ("Missing", LedStatus::Warn),
                        };
                        led_pill(
                            ui,
                            "DLSS RR",
                            rr_label,
                            rr_status,
                            Some("nvngx_dlssd.dll (NVIDIA DLSS Ray Reconstruction, experimental)"),
                        );
                        let (sl_label, sl_status, sl_tip) =
                            match (self.hw.streamline_present, self.hw.hags) {
                                (true, Some(true)) => (
                                    "Official FG",
                                    LedStatus::Ok,
                                    "Streamline SDK + Windows HAGS active",
                                ),
                                (true, Some(false)) => (
                                    "Needs HAGS",
                                    LedStatus::Warn,
                                    "Enable Windows HAGS + reboot for Streamline DLSS-G",
                                ),
                                (true, None) => (
                                    "HAGS unknown",
                                    LedStatus::Info,
                                    "Windows did not report HAGS; Auto uses the built-in DLSS FG path",
                                ),
                                (false, _) => (
                                    "Optional",
                                    LedStatus::Info,
                                    "Streamline SDK DLLs in streamline\\ enable official DLSS-G",
                                ),
                            };
                        led_pill(ui, "Streamline", sl_label, sl_status, Some(sl_tip));
                        led_pill(
                            ui,
                            "FSR",
                            if self.hw.fsr_present { "Found" } else { "Missing" },
                            if self.hw.fsr_present { LedStatus::Ok } else { LedStatus::Warn },
                            Some("fsr\\amd_fidelityfx_loader_dx12.dll (AMD FSR 3.1 / 4)"),
                        );
                    });
                    self.draw_missing_dlss(ui);

                    if self.hw.gpu_vendor == GpuVendor::Nvidia
                        && (!self.hw.dlss_present
                            || !self.hw.dlss_fg_present
                            || !self.hw.streamline_present)
                    {
                        let dlss_target = self.cfg.dlss_target();
                        let sl_target = self.cfg.resolved_runtime_root().join("streamline");
                        ui.add_space(4.0);
                        ui.horizontal_wrapped(|ui| {
                            if steel_button(ui, "dlss\\ Folder").clicked() {
                                self.open_own_folder(&dlss_target);
                            }
                            if !self.hw.streamline_present
                                && steel_button(ui, "streamline\\ Folder").clicked()
                            {
                                self.open_own_folder(&sl_target);
                            }
                        });
                    }
                });
    }

    /// The experimental Ray Reconstruction switch, what it needs and what is missing. It is taken
    /// at the next start of the game, so there is none in the game's own menu.
    fn draw_ray_reconstruction_card(&mut self, ui: &mut Ui) {
        let r = rr_strings(self.lang);
        let state = ray_reconstruction::state(&self.hw, &self.gfx);
        let mut on = self.cfg.ray_reconstruction;
        workbench_card(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label(egui::RichText::new("RAY RECONSTRUCTION").size(11.0).strong().color(AMIGA_AMBER));
                ui.label(egui::RichText::new(r.experimental).size(11.0).strong().color(LED_WARN));
            });
            ui.add_space(4.0);
            // What is on can always be switched off.
            ui.add_enabled(on || state != RrState::NeedsRtx, egui::Checkbox::new(&mut on, r.label))
                .on_hover_text(r.tip)
                .on_disabled_hover_text(r.needs_rtx);
            let note = match state {
                RrState::NeedsRtx => Some(r.needs_rtx),
                RrState::NeedsDlss => Some(r.needs_dlss),
                RrState::FileMissing => None,
                RrState::Ready => Some(r.ready),
            };
            if let Some(note) = note {
                let color = if on && state != RrState::Ready { LED_WARN } else { TEXT_SECONDARY };
                ui.add(egui::Label::new(egui::RichText::new(note).size(11.0).color(color)).wrap())
                    .on_hover_text(r.tip);
            }
            // Also where another upscaler is chosen for now: it is what the switch needs.
            if dlss_install::RAY_RECONSTRUCTION.missing(&self.hw)
                && callout_with_button(ui, LedStatus::Warn, r.file_missing, dlss_strings(self.lang).install_now)
            {
                self.open_dlss_popup();
            }
        });
        if on != self.cfg.ray_reconstruction {
            // No preset sets it, so the chosen preset stays the chosen one.
            self.cfg.ray_reconstruction = on;
            if let Err(e) = self.cfg.save(&self.cfg_path) {
                self.cfg.ray_reconstruction = !on;
                self.set_status(format!("Could not save launcher config: {e}"), true);
            }
        }
    }

    /// OptiScaler card on the Graphics page: status, on/off, OptiFG, the
    /// Neural Rendering switch, conflicts with fixes and GPU-matched links.
    fn draw_optiscaler_card(&mut self, ui: &mut Ui) {
        let o = opti_strings(self.lang);
        let mut toggle: Option<bool> = None;
        let mut nr_set: Option<bool> = None;
        let mut fix_d3d12 = false;
        let mut rescan = false;

        workbench_card(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label(
                    egui::RichText::new("OPTISCALER")
                        .size(11.0)
                        .strong()
                        .color(AMIGA_AMBER),
                );
                let (state_txt, status) = match self.opti.state {
                    OptiState::Active => (o.state_active, LedStatus::Ok),
                    OptiState::Parked => (o.state_parked, LedStatus::Info),
                    OptiState::Absent => (o.state_absent, LedStatus::Warn),
                };
                let detail = match (&self.opti.proxy, self.opti.variant) {
                    (Some(proxy), OptiVariant::NeuralRendering) => format!("{proxy} · {}", o.variant_nr),
                    (Some(proxy), OptiVariant::Official) => proxy.clone(),
                    (None, _) => String::new(),
                };
                led_pill(
                    ui,
                    state_txt,
                    &detail,
                    status,
                    self.opti.ini.as_ref().map(|p| p.display().to_string()).as_deref(),
                );
            });
            ui.add_space(4.0);
            ui.horizontal_wrapped(|ui| {
                ui.spacing_mut().item_spacing.x = 6.0;
                match self.opti.state {
                    OptiState::Active => {
                        if steel_button(ui, o.turn_off).clicked() {
                            toggle = Some(false);
                        }
                    }
                    OptiState::Parked => {
                        if orange_button(ui, o.turn_on).clicked() {
                            toggle = Some(true);
                        }
                    }
                    OptiState::Absent => {}
                }
                if steel_button(ui, o.folder).clicked() {
                    open_with_shell(&self.cfg.resolved_runtime_root().to_string_lossy());
                }
                if steel_button(ui, o.rescan).clicked() {
                    rescan = true;
                }
            });

            if self.opti.present() {
                ui.add_space(2.0);
                ui.horizontal(|ui| {
                    ui.label(
                        egui::RichText::new(if self.opti.optifg_on { o.optifg_on } else { o.optifg_off })
                            .size(11.0)
                            .color(TEXT_SECONDARY),
                    );
                });
                // DLSS 5 Neural Rendering: one switch, written to [DlssNr] Enabled only.
                let block = self.opti.nr_block(&self.hw);
                ui.horizontal(|ui| {
                    let mut nr = self.opti.nr_enabled;
                    let can_toggle = block.is_none() || self.opti.nr_enabled;
                    let resp = ui
                        .add_enabled(can_toggle, egui::Checkbox::new(&mut nr, o.nr_label))
                        .on_hover_text(o.nr_next_start);
                    if resp.changed() {
                        nr_set = Some(nr);
                    }
                    let reason = match block {
                        Some(NrBlock::NeedsFork) => Some(o.nr_needs_fork.to_owned()),
                        Some(NrBlock::NotNvidia) => Some(o.nr_not_nvidia.to_owned()),
                        Some(NrBlock::DriverTooOld(d)) => {
                            Some(format!("{} {}", o.nr_driver_old, driver_label(d)))
                        }
                        Some(NrBlock::NoRuntime) => Some(o.nr_no_runtime.to_owned()),
                        None => self
                            .opti
                            .nr_driver_below_recommended()
                            .map(|d| format!("{} {}", o.nr_driver_old, driver_label(d))),
                    };
                    if let Some(reason) = reason {
                        ui.add(
                            egui::Label::new(egui::RichText::new(&reason).size(10.5).color(TEXT_MUTED))
                                .truncate(),
                        )
                        .on_hover_text(&reason);
                    }
                });
            }

            if self.opti.risky_proxy_active() {
                ui.add_space(2.0);
                callout_banner(ui, LedStatus::Warn, o.warn_version_dll);
                ui.add_space(2.0);
            }

            // Conflicts with one-click fixes where a safe fix exists.
            if self.opti.foreign_d3d12core.is_some() {
                ui.horizontal(|ui| {
                    if orange_button(ui, o.fix).clicked() {
                        fix_d3d12 = true;
                    }
                    ui.add(
                        egui::Label::new(egui::RichText::new(o.conf_d3d12).size(11.0).color(LED_WARN))
                            .truncate(),
                    )
                    .on_hover_text(o.conf_d3d12);
                });
            }
            if self.opti.several_active() {
                let several = format!("{}: {}", o.conf_several, self.opti.active_proxies.join(", "));
                ui.add(egui::Label::new(egui::RichText::new(&several).size(11.0).color(LED_WARN)).truncate())
                    .on_hover_text(format!("{several}\n\n{}", o.conf_several_tip));
            }
            if !self.opti.misplaced.is_empty() {
                let where_ = self
                    .opti
                    .misplaced
                    .iter()
                    .map(|p| p.display().to_string())
                    .collect::<Vec<_>>()
                    .join("\n");
                ui.add(
                    egui::Label::new(egui::RichText::new(o.conf_misplaced).size(11.0).color(LED_WARN)).truncate(),
                )
                .on_hover_text(where_);
            }
            if let Some(path) = &self.opti.nr_runtime_misplaced {
                ui.add(
                    egui::Label::new(egui::RichText::new(o.conf_nr_runtime).size(11.0).color(LED_WARN)).truncate(),
                )
                .on_hover_text(format!("{}\n\n{}", o.conf_nr_runtime, path.display()));
            }

            // GPU-matched download links (third-party mods clearly marked).
            let links = recommended_links(&self.hw, &self.opti);
            if !links.is_empty() {
                ui.add_space(4.0);
                ui.label(
                    egui::RichText::new(format!("{} · {}", o.links_heading, self.hw.short_gpu_label()))
                        .size(11.0)
                        .color(TEXT_MUTED),
                );
                ui.horizontal_wrapped(|ui| {
                    ui.spacing_mut().item_spacing.x = 5.0;
                    for link in &links {
                        let label = if link.third_party {
                            format!("{} ↗ · {}", link.name, o.third_party)
                        } else {
                            format!("{} ↗", link.name)
                        };
                        let tip = if link.third_party {
                            format!("{}\n\n{}", link.url, o.third_party_tip)
                        } else {
                            link.url.to_owned()
                        };
                        let btn = ui
                            .add(
                                egui::Button::new(egui::RichText::new(label).size(11.5).color(if link.third_party {
                                    AMIGA_AMBER_HOVER
                                } else {
                                    TEXT_PRIMARY
                                }))
                                .fill(PANEL_RAISED)
                                .stroke(Stroke::new(
                                    1.0_f32,
                                    if link.third_party { AMIGA_AMBER } else { INPUT_BORDER },
                                ))
                                .corner_radius(CornerRadius::same(6))
                                .min_size(Vec2::new(0.0, 26.0)),
                            )
                            .on_hover_cursor(egui::CursorIcon::PointingHand)
                            .on_hover_text(tip);
                        if btn.clicked() {
                            open_with_shell(link.url);
                        }
                    }
                });
                if !self.opti.present() {
                    ui.label(egui::RichText::new(o.install_hint).size(10.5).color(TEXT_MUTED));
                }
            }
        });

        let root = self.cfg.resolved_runtime_root();
        let game_dir = self.game_dir();
        if let Some(enable) = toggle
            && let Some(proxy) = self.opti.proxy.clone()
        {
            let (done, names) = if enable {
                (set_optiscaler_enabled(&root, &proxy, true, game_dir.as_deref()), proxy)
            } else {
                (turn_optiscaler_off(&root, &self.opti, game_dir.as_deref()), self.opti.active_proxies.join(", "))
            };
            match done {
                Ok(()) => self.set_status(
                    format!("OptiScaler {} ({names}).", if enable { "on" } else { "off" }),
                    false,
                ),
                Err(e) => self.set_status(format!("OptiScaler: {e:#}"), true),
            }
            rescan = true;
        }
        if let Some(enable) = nr_set {
            match set_nr_enabled(&root, enable, game_dir.as_deref()) {
                Ok(backup) => self.set_status(
                    format!(
                        "Neural Rendering {} in OptiScaler.ini (backup: {}).",
                        if enable { "on" } else { "off" },
                        backup.display()
                    ),
                    false,
                ),
                Err(e) => self.set_status(format!("OptiScaler.ini: {e:#}"), true),
            }
            rescan = true;
        }
        if fix_d3d12 {
            match park_foreign_d3d12core(&root, game_dir.as_deref()) {
                Ok(to) => self.set_status(format!("D3D12Core.dll moved to {}.", to.display()), false),
                Err(e) => self.set_status(format!("D3D12Core.dll: {e:#}"), true),
            }
            rescan = true;
        }
        if rescan {
            self.rescan_optiscaler();
        }
    }

    fn game_dir(&self) -> Option<PathBuf> {
        self.cfg
            .valid_game_exe()
            .and_then(|p| p.parent().map(std::path::Path::to_path_buf))
    }

    /// Re-scans OptiScaler and applies the Legend upscaler / frame generation coupling.
    fn rescan_optiscaler(&mut self) {
        self.opti = scan_optiscaler(
            &self.cfg.resolved_runtime_root(),
            self.game_dir().as_deref(),
            self.opti.nvidia_driver,
        );
        self.sync_optiscaler_coupling();
    }

    /// While OptiScaler is active, Legend feeds it the matching upscaler input
    /// (NVIDIA: DLSS, AMD / Intel: FSR 3.1) and keeps its own frame generation
    /// off whenever OptiFG is on. Switching OptiScaler off restores what the
    /// player had before.
    fn sync_optiscaler_coupling(&mut self) {
        if self.probe_pending() {
            return;
        }
        let active = self.opti.state == OptiState::Active;
        let mut changed = false;
        match (active, self.cfg.optiscaler_saved.is_some()) {
            (true, false) => {
                self.cfg.optiscaler_saved = Some(SavedUpscale {
                    upscaler: self.gfx.upscaler.clone(),
                    frame_generation: self.gfx.frame_generation.clone(),
                });
                let input = if self.hw.gpu_vendor == GpuVendor::Nvidia && self.hw.dlss_present {
                    Some("dlss")
                } else if self.hw.fsr_present {
                    Some("fsr")
                } else {
                    None
                };
                if let Some(input) = input {
                    self.gfx.upscaler = input.to_owned();
                }
                changed = true;
            }
            (false, true) => {
                if let Some(saved) = self.cfg.optiscaler_saved.take() {
                    self.gfx.upscaler = saved.upscaler;
                    self.gfx.frame_generation = saved.frame_generation;
                }
                changed = true;
            }
            _ => {}
        }
        if active && self.opti.optifg_on && self.gfx.frame_generation != "off" {
            self.gfx.frame_generation = "off".to_owned();
            changed = true;
        }
        if changed {
            self.cfg.active_preset = None;
            let _ = self.save_all();
        }
    }

    fn draw_ultrawide_row(&mut self, ui: &mut Ui) -> bool {
        let mut changed = false;
        let (mon_w, mon_h) = (self.hw.monitor_width, self.hw.monitor_height);
        let monitor_uw = monitor_is_ultrawide(mon_w, mon_h);
        let allowed = ultrawide_allowed(&self.hw);
        let active = is_ultrawide_resolution(&self.gfx.resolution);
        let tip = "Ultrawide renders natively at 3440x1440 (21:9), 3840x1200 (32:10) or 5120x1440 (32:9). Needs >= 14 GB VRAM.";
        ui.label(egui::RichText::new("Aspect").size(12.0).strong().color(TEXT_PRIMARY))
            .on_hover_text(tip);
        ui.horizontal(|ui| {
            if segment_button(ui, "16:9", !active).on_hover_text(tip).clicked() && active {
                self.gfx.resolution = ultrawide_switch_resolution(&self.hw, false).to_owned();
                self.gfx.use_custom_resolution = false;
                changed = true;
            }
            let uw = ui
                .add_enabled_ui(allowed || active, |ui| segment_button(ui, "Ultrawide", active))
                .inner
                .on_hover_text(tip)
                .on_disabled_hover_text("Native ultrawide output needs a GPU with >= 14 GB VRAM");
            if uw.clicked() && !active {
                self.gfx.resolution = ultrawide_switch_resolution(&self.hw, true).to_owned();
                self.gfx.use_custom_resolution = false;
                changed = true;
            }
            let (hint, color) = if mon_w == 0 || mon_h == 0 {
                ("Monitor?".to_owned(), TEXT_MUTED)
            } else if monitor_uw && !active && allowed {
                (format!("{} detected", monitor_aspect_label(mon_w, mon_h)), C64_CYAN)
            } else if active && !monitor_uw {
                ("Letterbox".to_owned(), AMIGA_AMBER)
            } else {
                (monitor_aspect_label(mon_w, mon_h).to_owned(), TEXT_MUTED)
            };
            ui.label(egui::RichText::new(hint).size(11.0).color(color))
                .on_hover_text(format!("Primary monitor: {mon_w}x{mon_h}"));
        });
        ui.end_row();
        changed
    }

    fn draw_low_vram_1440p_row(&mut self, ui: &mut Ui) -> bool {
        let mut changed = false;
        let possible = low_vram_1440p_possible(&self.hw);
        let disabled_why = if low_vram_1440p_class(&self.hw) {
            "Needs DLSS or FSR installed to render below 1440p"
        } else {
            "Only for the 8 GB class (7.5 to 10 GB VRAM)"
        };
        let tip = "Unlock 1440p on 8 GB VRAM (Experimental — use with DLSS/FSR Performance, FG Off).";
        ui.label(egui::RichText::new("VRAM Override").size(12.0).strong().color(TEXT_PRIMARY))
            .on_hover_text(tip);
        ui.vertical(|ui| {
            let mut unlock = self.cfg.unlock_1440p_low_vram;
            let toggle = ui
                .add_enabled(
                    possible || unlock,
                    egui::Checkbox::new(&mut unlock, "Unlock 1440p on 8 GB (Exp.)"),
                )
                .on_hover_text(tip)
                .on_disabled_hover_text(disabled_why);
            if toggle.changed() {
                self.cfg.unlock_1440p_low_vram = unlock;
                let monitor_fits = self.hw.monitor_width == 0
                    || (self.hw.monitor_width >= 2560 && self.hw.monitor_height >= 1440);
                if unlock && monitor_fits {
                    self.gfx.resolution = "2560x1440".to_owned();
                    self.gfx.use_custom_resolution = false;
                    self.gfx.upscaler_mode = "performance".to_owned();
                }
                changed = true;
            }
            if self.cfg.unlock_1440p_low_vram {
                ui.label(
                    egui::RichText::new("Over 8 GB budget: Performance upscaling, no FG")
                        .size(10.5)
                        .color(AMIGA_AMBER),
                )
                .on_hover_text(tip);
            }
        });
        ui.end_row();
        changed
    }

    // -------------------------------------------------------------------------
    // Page 3: SAVES & IMPORT
    // -------------------------------------------------------------------------
    fn draw_saves_tab(&mut self, ui: &mut Ui) {
        let s = strings(self.lang);
        page_header(ui, s.saves_title, s.saves_subtitle);

        ui.columns(2, |cols| {
            cols[0].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, s.saves_sec_import);
                    ui.label(
                        egui::RichText::new(s.saves_import_desc)
                            .size(12.0)
                            .color(TEXT_SECONDARY),
                    );
                    ui.add_space(10.0);
                    ui.horizontal_wrapped(|ui| {
                        if orange_button(ui, s.saves_import_btn).clicked() {
                            self.pick_import_source();
                        }
                        let backups = ImportTargets::for_config(&self.cfg).backups_root;
                        if backups.is_dir()
                            && steel_button(ui, s.saves_open_backups)
                                .on_hover_text(backups.display().to_string())
                                .clicked()
                        {
                            open_with_shell(&backups.to_string_lossy());
                        }
                        if steel_button(ui, s.saves_open_data).clicked() {
                            let data = self.cfg.resolved_data_dir();
                            let _ = std::fs::create_dir_all(&data);
                            open_with_shell(&data.to_string_lossy());
                        }
                    });
                });

                ui.add_space(10.0);

                workbench_card(ui, |ui| {
                    section_heading(ui, "Game Executable (Read-Only)");
                    let game_path = if self.cfg.game_exe.is_empty() {
                        "Not selected yet".to_owned()
                    } else {
                        self.cfg.game_exe.clone()
                    };
                    managed_path_row(ui, "game_scarlett_master.exe", &game_path);
                    managed_path_row(
                        ui,
                        "Active settings.ini",
                        &self.ini_path.display().to_string(),
                    );
                    if steel_button(ui, s.play_change_btn).clicked() {
                        self.pick_game_exe();
                    }
                });
            });

            cols[1].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, s.saves_sec_health);
                    if self.settings_audit.needs_attention() && !self.settings_audit_dismissed {
                        callout_banner(ui, LedStatus::Warn, s.saves_health_warn);
                        ui.add_space(8.0);
                        ui.label(
                            egui::RichText::new(self.settings_audit.short_summary())
                                .size(12.0)
                                .strong()
                                .color(TEXT_PRIMARY),
                        );
                        let keys = self.settings_audit.preview_keys(16);
                        if !keys.is_empty() {
                            ui.add_space(4.0);
                            ui.add(
                                egui::Label::new(
                                    egui::RichText::new(keys)
                                        .size(11.0)
                                        .monospace()
                                        .color(TEXT_SECONDARY),
                                )
                                .wrap(),
                            );
                        }
                        ui.add_space(10.0);
                        ui.horizontal(|ui| {
                            if orange_button(ui, s.saves_clean_btn).clicked() {
                                self.cleanup_dialog = Some(SettingsCleanupDialog::Review);
                            }
                            if steel_button(ui, s.saves_ignore_btn).clicked() {
                                self.settings_audit_dismissed = true;
                            }
                        });
                    } else {
                        callout_banner(ui, LedStatus::Ok, s.saves_health_ok);
                    }
                });
            });
        });
    }

    // -------------------------------------------------------------------------
    // Page 4: SYSTEM & CACHE
    // -------------------------------------------------------------------------
    fn change_cache(&mut self, folder: Option<PathBuf>) {
        let mut cfg = self.cfg.clone();
        match cfg
            .choose_cache(folder.as_deref())
            .and_then(|_| cfg.save(&self.cfg_path))
        {
            Ok(()) => {
                self.cfg = cfg;
                self.refresh_probe();
                self.set_status("Cache path saved. Existing files stay in place.", false);
            }
            Err(e) => self.set_status(format!("Cannot change cache folder: {e}"), true),
        }
    }

    fn draw_system_tab(&mut self, ui: &mut Ui) {
        let s = strings(self.lang);
        page_header(ui, s.sys_title, s.sys_subtitle);

        ui.columns(2, |cols| {
            cols[0].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, s.sys_sec_paths);
                    managed_path_row(
                        ui,
                        "Save & Settings Data",
                        &self.cfg.resolved_data_dir().display().to_string(),
                    );
                    managed_path_row(
                        ui,
                        "Shader & Pipeline Cache",
                        &self.cfg.resolved_cache_dir().display().to_string(),
                    );
                    managed_path_row(
                        ui,
                        "Diagnostic Logs",
                        &self.cfg.resolved_logs_dir().display().to_string(),
                    );
                    managed_path_row(
                        ui,
                        "DLSS / Upscaler Folder",
                        &self
                            .cfg
                            .resolved_dlss_dir()
                            .map_or_else(|| "Built-in / Auto".to_owned(), |p| p.display().to_string()),
                    );
                    ui.add_space(6.0);
                    ui.horizontal_wrapped(|ui| {
                        ui.spacing_mut().item_spacing.x = 6.0;
                        if steel_button(ui, s.sys_choose_cache).clicked()
                            && let Some(path) = rfd::FileDialog::new()
                                .set_title("Choose Cache Folder")
                                .pick_folder()
                        {
                            self.change_cache(Some(path));
                        }
                        if steel_button(ui, s.sys_open_cache).clicked() {
                            match self.cfg.checked_cache_dir().and_then(|dir| {
                                std::fs::create_dir_all(&dir)?;
                                Ok(dir)
                            }) {
                                Ok(dir) => open_with_shell(&dir.to_string_lossy()),
                                Err(e) => self.set_status(format!("Cannot open cache folder: {e}"), true),
                            }
                        }
                        if steel_button(ui, s.sys_reset_default)
                            .on_hover_text("Use automatic cache selection again. No files are deleted.")
                            .clicked()
                        {
                            self.change_cache(None);
                        }
                    });
                });

                ui.add_space(10.0);

                workbench_card(ui, |ui| {
                    section_heading(ui, "C64 Prestart & Hardware Probe");
                    ui.horizontal_wrapped(|ui| {
                        let preview_running = self.preview_intro_active.load(Ordering::Relaxed);
                        if ui
                            .add_enabled(
                                !preview_running,
                                egui::Button::new(
                                    egui::RichText::new(if preview_running {
                                        s.quick_c64_open
                                    } else {
                                        s.quick_preview_c64
                                    })
                                    .size(12.0)
                                    .color(TEXT_PRIMARY),
                                )
                                .fill(PANEL_RAISED)
                                .stroke(Stroke::new(1.0_f32, INPUT_BORDER))
                                .corner_radius(CornerRadius::same(6))
                                .min_size(Vec2::new(0.0, 30.0)),
                            )
                            .clicked()
                        {
                            spawn_preview_window(self.preview_intro_active.clone());
                        }
                        if steel_button(ui, s.sys_rescan_btn).clicked() {
                            self.start_probe(&ui.ctx().clone());
                        }
                    });
                });
            });

            cols[1].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, s.sys_sec_guard);
                    egui::Grid::new("sys_guard_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(14.0, 6.0))
                        .show(ui, |ui| {
                            let nv_status = match self.hw.gpu_vendor {
                                GpuVendor::Nvidia => self
                                    .hw
                                    .nvidia_shader_heap_label()
                                    .unwrap_or_else(|| "Unknown (NVAPI unavailable)".to_owned()),
                                _ => "Not required (Non-NVIDIA GPU)".to_owned(),
                            };
                            summary_row(ui, "NVIDIA Shader Heap", &nv_status);
                            summary_row(ui, "VRAM Management", "Auto (Driver Budget · Protected)");
                            summary_row(
                                ui,
                                "Pipeline Commit Guard",
                                "Safe (keep_graphics_pipelines = Off)",
                            );
                            summary_row(ui, "GPU Timing Overhead", "Disabled (Full Performance)");
                            let agility_txt = self
                                .hw
                                .agility_sdk_version
                                .map_or_else(|| "OS Inbox".to_owned(), |v| format!("Agility SDK 1.{v} (OK)"));
                            summary_row(ui, "Direct3D 12 Runtime", &agility_txt);
                        });

                    if self.hw.missing_win10_agility_sdk() {
                        ui.add_space(8.0);
                        callout_banner(
                            ui,
                            LedStatus::Error,
                            "Windows 10 requires D3D12\\D3D12Core.dll (Agility SDK 1.620) beside Legend-FAC.exe.",
                        );
                    } else if self.hw.needs_nvidia_shader_heap_fix() {
                        ui.add_space(8.0);
                        callout_banner(
                            ui,
                            LedStatus::Warn,
                            s.heap_required,
                        );
                        ui.add_space(6.0);
                        if orange_button(ui, s.sys_fix_nv_heap).clicked() {
                            let _ = self.apply_nv_heap_fix_now();
                        }
                    }
                });

                ui.add_space(10.0);

                workbench_card(ui, |ui| {
                    section_heading(ui, s.sys_sec_cache);
                    egui::Grid::new("sys_cache_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(14.0, 6.0))
                        .show(ui, |ui| {
                            summary_row(
                                ui,
                                "Shader Cache",
                                &format!(
                                    "{} ({} files)",
                                    format_bytes(self.hw.cache.shaders_bytes),
                                    self.hw.cache.shaders_files
                                ),
                            );
                            summary_row(
                                ui,
                                "Pipeline Cache",
                                &format!(
                                    "{} ({} files)",
                                    format_bytes(self.hw.cache.pipelines_bytes),
                                    self.hw.cache.pipelines_files
                                ),
                            );
                            summary_row(
                                ui,
                                "created-pipelines.bin",
                                if self.hw.cache.has_created_pipelines_bin {
                                    "Present (warm PSO catalog ready)"
                                } else {
                                    "Not present (cold start will generate)"
                                },
                            );
                        });

                    ui.add_space(8.0);
                    ui.horizontal_wrapped(|ui| {
                        if danger_button(ui, s.sys_clear_shaders).clicked() {
                            self.confirm_clear = Some(ConfirmClearKind::Shaders);
                        }
                        if danger_button(ui, s.sys_clear_pipelines).clicked() {
                            self.confirm_clear = Some(ConfirmClearKind::Pipelines);
                        }
                    });
                    ui.add_space(4.0);
                    ui.label(
                        egui::RichText::new(
                            "Cache clearing deletes only derived files — saves, settings.ini, and game folder stay untouched.",
                        )
                        .size(11.0)
                        .color(TEXT_MUTED),
                    );
                });
            });
        });
    }

    // -------------------------------------------------------------------------
    // Page 5: LOGS, UPDATES & CREDITS
    // -------------------------------------------------------------------------
    fn draw_logs_updates_tab(&mut self, ui: &mut Ui, ctx: &egui::Context) {
        let s = strings(self.lang);
        page_header(ui, s.logs_title, s.logs_subtitle);

        ui.columns(2, |cols| {
            cols[0].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, s.logs_sec_diag);
                    ui.horizontal_wrapped(|ui| {
                        let zip_busy = self.zip_logs_running.load(Ordering::Relaxed);
                        let zip_btn = ui.add_enabled(
                            !zip_busy,
                            egui::Button::new(
                                egui::RichText::new(if zip_busy {
                                    s.logs_packaging_btn
                                } else {
                                    s.logs_package_btn
                                })
                                .size(12.0)
                                .strong()
                                .color(if zip_busy { TEXT_MUTED } else { TEXT_DARK }),
                            )
                            .fill(if zip_busy { PANEL_RAISED } else { AMIGA_AMBER })
                            .stroke(Stroke::new(
                                1.0_f32,
                                if zip_busy { INPUT_BORDER } else { AMIGA_AMBER_HOVER },
                            ))
                            .corner_radius(CornerRadius::same(6))
                            .min_size(Vec2::new(0.0, 30.0)),
                        );
                        if zip_btn.clicked() {
                            self.trigger_zip_logs(ctx.clone());
                        }
                        if steel_button(ui, s.logs_open_btn).clicked() {
                            let logs = self.cfg.resolved_logs_dir();
                            let _ = std::fs::create_dir_all(&logs);
                            open_with_shell(&logs.to_string_lossy());
                        }
                    });
                });

                ui.add_space(10.0);

                workbench_card(ui, |ui| {
                    section_heading(ui, s.logs_sec_updates);
                    ui.horizontal(|ui| {
                        ui.label(
                            egui::RichText::new(format!("v{LEGEND_VERSION} · {LEGEND_GIT_SHA}"))
                                .size(13.0)
                                .strong()
                                .color(TEXT_PRIMARY),
                        );
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            if steel_button(ui, s.logs_check_now).clicked() {
                                self.trigger_update_check(ctx.clone());
                            }
                        });
                    });
                    ui.add_space(4.0);
                    if ui
                        .checkbox(
                            &mut self.cfg.check_updates_on_startup,
                            egui::RichText::new(s.logs_check_startup).color(TEXT_PRIMARY),
                        )
                        .changed()
                    {
                        let _ = self.cfg.save(&self.cfg_path);
                    }

                    ui.add_space(8.0);
                    let snapshot = self
                        .update_state
                        .lock()
                        .map(|g| g.clone())
                        .unwrap_or(UpdateCheckState::Idle);
                    match snapshot {
                        UpdateCheckState::Idle => {
                            callout_banner(ui, LedStatus::Info, "Click Check Now to query GitHub releases.");
                        }
                        UpdateCheckState::Checking => {
                            callout_banner(ui, LedStatus::Info, "Checking GitHub releases via native WinHTTP...");
                        }
                        UpdateCheckState::NoReleasePublished => {
                            callout_banner(ui, LedStatus::Info, "No public release published yet on fixafail/Legend.");
                        }
                        UpdateCheckState::UpToDate { latest_tag, notes } => {
                            callout_banner(
                                ui,
                                LedStatus::Ok,
                                &format!("Legend is up to date (latest: {latest_tag})."),
                            );
                            if !notes.trim().is_empty() {
                                ui.add_space(6.0);
                                egui::ScrollArea::vertical().max_height(120.0).show(ui, |ui| {
                                    ui.label(
                                        egui::RichText::new(notes.trim())
                                            .size(11.5)
                                            .color(TEXT_SECONDARY),
                                    );
                                });
                            }
                        }
                        UpdateCheckState::OfflineOrError(msg) => {
                            callout_banner(ui, LedStatus::Warn, &msg);
                        }
                        UpdateCheckState::UpdateAvailable(release) => {
                            callout_banner(
                                ui,
                                LedStatus::Ok,
                                &format!(
                                    "New verified release: {} (SHA-256: {})",
                                    release.tag,
                                    if release.checksum_asset.is_some() {
                                        "Present"
                                    } else {
                                        "Missing"
                                    }
                                ),
                            );
                            ui.add_space(6.0);
                            if !release.notes.trim().is_empty() {
                                egui::Frame::new()
                                    .fill(CANVAS_BG)
                                    .corner_radius(CornerRadius::same(6))
                                    .inner_margin(Margin::same(8))
                                    .stroke(Stroke::new(1.0_f32, BEVEL_HIGHLIGHT))
                                    .show(ui, |ui| {
                                        egui::ScrollArea::vertical().max_height(100.0).show(ui, |ui| {
                                            ui.label(
                                                egui::RichText::new(release.notes.trim())
                                                    .size(11.5)
                                                    .color(TEXT_PRIMARY),
                                            );
                                        });
                                    });
                                ui.add_space(6.0);
                            }
                            ui.horizontal(|ui| {
                                let can_install =
                                    release.zip_asset.is_some() && release.checksum_asset.is_some();
                                if amber_cta_button(ui, s.logs_download_install, can_install).clicked()
                                    && can_install
                                    && !self.dlss_still_comes()
                                {
                                    self.trigger_verified_install(release.clone(), ctx.clone());
                                }
                                if steel_button(ui, s.logs_open_github).clicked() {
                                    open_with_shell(&release.html_url);
                                }
                            });
                        }
                    }

                    let inst = self
                        .install_state
                        .lock()
                        .map(|g| g.clone())
                        .unwrap_or(InstallState::Idle);
                    match inst {
                        InstallState::Idle => {}
                        InstallState::Working { stage, bytes_total, .. } => {
                            let done = self.install_progress_bytes.load(Ordering::Relaxed);
                            ui.add_space(6.0);
                            ui.label(egui::RichText::new(stage).size(11.5).color(AMIGA_AMBER));
                            let frac = if bytes_total > 0 {
                                (done as f32 / bytes_total as f32).clamp(0.0, 1.0)
                            } else {
                                0.0
                            };
                            ui.add(
                                egui::ProgressBar::new(frac).text(format!(
                                    "{} / {}",
                                    format_bytes(done),
                                    format_bytes(bytes_total)
                                )),
                            );
                        }
                        InstallState::StagedReady {
                            staging_dir,
                            files_count,
                            relaunching,
                        } => {
                            ui.add_space(6.0);
                            callout_banner(
                                ui,
                                LedStatus::Ok,
                                &format!(
                                    "Verified {files_count} files in {} ({}).",
                                    staging_dir.display(),
                                    if relaunching { "relaunching..." } else { "ready" }
                                ),
                            );
                        }
                        InstallState::Failed(err) => {
                            ui.add_space(6.0);
                            callout_banner(ui, LedStatus::Error, &format!("Update aborted: {err}"));
                        }
                    }
                });
            });

            cols[1].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, s.logs_sec_credits);
                    ui.horizontal(|ui| {
                        if let Some(icon) = &self.icon_tex {
                            ui.image((icon.id(), Vec2::splat(52.0)));
                            ui.add_space(8.0);
                        }
                        ui.vertical(|ui| {
                            ui.label(
                                egui::RichText::new("Legend — Independent Compatibility Layer")
                                    .size(13.5)
                                    .strong()
                                    .color(TEXT_PRIMARY),
                            );
                            ui.label(
                                egui::RichText::new(
                                    "GNU GPL-3.0-or-later. Contains no game files, game assets, or proprietary SDK binaries.",
                                )
                                .size(11.0)
                                .color(TEXT_SECONDARY),
                            );
                            ui.add_space(6.0);
                            ui.horizontal(|ui| {
                                if steel_button(ui, "GitHub: fixafail/Legend").clicked() {
                                    open_with_shell(REPO_URL);
                                }
                                if steel_button(ui, "Community: Fluxer").clicked() {
                                    open_with_shell(COMMUNITY_URL);
                                }
                            });
                        });
                    });

                    ui.add_space(10.0);
                    egui::Grid::new("credits_grid")
                        .num_columns(2)
                        .min_col_width(120.0)
                        .max_col_width(340.0)
                        .spacing(Vec2::new(12.0, 6.0))
                        .show(ui, |ui| {
                            summary_row(
                                ui,
                                "larpcity/larp",
                                "Direct upstream base (GPL-3.0-or-later): scoped shader cache keys, multi-vendor GPU/Linux work.",
                            );
                            summary_row(ui, "CNF", "Original larp foundation (commit 1c2a608, GPL-3.0-or-later).");
                            summary_row(
                                ui,
                                "VIctory (Marvisak)",
                                "Original Xbox Series compatibility layer foundation (GPL-3.0-or-later).",
                            );
                            summary_row(
                                ui,
                                "Darner (TrustNo1)",
                                "DualSense HID, button prompts, nv-profile, HDR10, exposure, AMD & mouse camera work.",
                            );
                            summary_row(ui, "XCL (ivall)", "Behavioral reference (GPL-2.0-only).");
                            summary_row(
                                ui,
                                "Legend Contributors",
                                "Offline RDNA 2 differential oracle, DXIL optimizer, VRAM/RAM resilience & Legend launcher.",
                            );
                        });
                });
            });
        });
    }

    // -------------------------------------------------------------------------
    // Modals: Preset `?` Benefit Popover, Import, Cleanup, Clear Cache
    // -------------------------------------------------------------------------
    fn draw_preset_help_modal(&mut self, ctx: &egui::Context) {
        let Some(preset) = self.preset_help else {
            return;
        };
        let s = strings(self.lang);
        if !preset.available(&self.hw) {
            self.preset_help = None;
            return;
        }
        let benefits = preset_benefits(preset, self.lang);
        let mut close = false;
        let mut apply_now = false;

        if ctx.input(|i| i.key_pressed(egui::Key::Escape)) {
            close = true;
        }

        egui::Window::new(preset.title_for(&self.hw))
            .collapsible(false)
            .resizable(false)
            .anchor(egui::Align2::CENTER_CENTER, Vec2::ZERO)
            .fixed_size(Vec2::new(470.0, 238.0))
            .show(ctx, |ui| {
                ui.label(
                    egui::RichText::new(s.help_modal_heading)
                        .size(11.0)
                        .strong()
                        .color(AMIGA_AMBER),
                );
                ui.add_space(2.0);
                ui.label(
                    egui::RichText::new(benefits.tagline)
                        .size(14.5)
                        .strong()
                        .color(TEXT_PRIMARY),
                );
                ui.add_space(10.0);

                for point in benefits.points {
                    ui.horizontal_top(|ui| {
                        ui.label(
                            egui::RichText::new("✓")
                                .size(13.0)
                                .strong()
                                .color(AMIGA_AMBER),
                        );
                        ui.add(
                            egui::Label::new(
                                egui::RichText::new(point)
                                    .size(12.5)
                                    .color(TEXT_PRIMARY),
                            )
                            .wrap(),
                        );
                    });
                    ui.add_space(5.0);
                }

                ui.add_space(10.0);
                ui.horizontal(|ui| {
                    if orange_button(ui, s.help_modal_apply).clicked() {
                        apply_now = true;
                        close = true;
                    }
                    if steel_button(ui, s.btn_close).clicked() {
                        close = true;
                    }
                });
            });

        if apply_now {
            self.apply_selected_preset(preset);
        }
        if close {
            self.preset_help = None;
        }
    }

    /// What of NVIDIA's DLSS is there and what is missing, the download of the missing files, and the
    /// same by hand.
    fn draw_dlss_popup(&mut self, ctx: &egui::Context) {
        let Some(mut popup) = self.dlss_popup else {
            return;
        };
        let t = dlss_strings(self.lang);
        let step = self.dlss_work.step();
        let working = matches!(step, InstallStep::Fetching { .. });
        let missing = dlss_install::missing(&self.hw);
        let mib = |bytes: u64| format!("{:.0} MB", bytes as f64 / f64::from(1 << 20));
        let text = |text: &str| egui::RichText::new(text).size(12.0).color(TEXT_SECONDARY);
        let mut close = ctx.input(|i| i.key_pressed(egui::Key::Escape));
        let (mut install, mut recheck, mut use_dlss, mut open) = (false, false, false, None);
        // A rescan is on its way: what is missing is known once it is back.
        let known = !self.probe_pending();

        egui::Window::new(t.title)
            .collapsible(false)
            .resizable(false)
            .anchor(egui::Align2::CENTER_CENTER, Vec2::ZERO)
            .frame(egui::Frame::window(&ctx.style()).inner_margin(Margin::symmetric(16, 12)))
            .show(ctx, |ui| {
                ui.set_width(640.0);
                ui.add_space(6.0);
                egui::Grid::new("dlss_files").num_columns(3).spacing(Vec2::new(12.0, 6.0)).show(ui, |ui| {
                    for library in dlss_install::ALL {
                        let (label, status) = if library.present(&self.hw) {
                            (t.found, LedStatus::Ok)
                        } else if library.usable(&self.hw) {
                            (t.missing, LedStatus::Warn)
                        } else {
                            (t.not_needed, LedStatus::Info)
                        };
                        led_pill(ui, library.name, label, status, None);
                        ui.label(egui::RichText::new(library.title).size(12.5).strong().color(TEXT_PRIMARY));
                        ui.label(text(&mib(library.size)));
                        ui.end_row();
                    }
                });
                ui.add_space(4.0);

                if missing.is_empty() {
                    let said = self.dlss_outcome(&step).filter(|(_, is_error)| !is_error);
                    callout_banner(ui, LedStatus::Ok, said.as_ref().map_or(t.all_there, |(said, _)| said));
                    if !ray_reconstruction::dlss_chosen(&self.gfx) && self.hw.dlss_present {
                        ui.horizontal(|ui| {
                            let name = self.gfx.upscaler.to_uppercase();
                            ui.label(text(&format!("{} {name}", t.upscaler_is)));
                            use_dlss = ui.add_enabled_ui(known, |ui| steel_button(ui, t.use_dlss).clicked()).inner;
                        });
                    }
                } else {
                    ui.label(text(&t.source.replace("{tag}", dlss_install::TAG)));
                    ui.horizontal(|ui| {
                        let accept = egui::RichText::new(t.accept).size(12.5).strong().color(TEXT_PRIMARY);
                        ui.add_enabled(!working, egui::Checkbox::new(&mut popup.accepted, accept));
                        let url = dlss_install::licence_url();
                        if steel_button(ui, &format!("{} ↗", t.read_licence)).on_hover_text(&url).clicked() {
                            open_with_shell(&url);
                        }
                    });
                    if let InstallStep::Fetching { nth, of, library } = step {
                        let done = self.dlss_work.bytes.load(Ordering::Relaxed);
                        ui.label(text(&format!("{} {nth}/{of}: {}", t.downloading, library.name)));
                        ui.add(
                            egui::ProgressBar::new((done as f32 / library.size as f32).clamp(0.0, 1.0))
                                .text(format!("{} / {}", mib(done), mib(library.size))),
                        );
                    } else {
                        let update = self.update_on_its_way();
                        ui.add_enabled_ui(popup.accepted && update.is_none() && known, |ui| {
                            install = orange_button(ui, t.download).clicked();
                        });
                        if let Some(stage) = update {
                            callout_banner(ui, LedStatus::Info, &stage);
                        }
                        if let Some((said, true)) = self.dlss_outcome(&step) {
                            callout_banner(ui, LedStatus::Error, &said);
                        }
                    }

                    ui.separator();
                    ui.label(egui::RichText::new(t.by_hand).size(12.5).strong().color(AMIGA_AMBER));
                    for (i, step) in t.steps.iter().enumerate() {
                        ui.label(text(&format!("{}. {step}", i + 1)));
                    }
                    ui.horizontal_wrapped(|ui| {
                        if steel_button(ui, &format!("{} ↗", t.open_repo)).on_hover_text(NVIDIA_DLSS_URL).clicked() {
                            open_with_shell(NVIDIA_DLSS_URL);
                        }
                        let folder = self.cfg.dlss_target();
                        if steel_button(ui, t.open_folder).on_hover_text(folder.to_string_lossy()).clicked() {
                            open = Some(folder);
                        }
                        recheck = steel_button(ui, t.check_again).clicked();
                    });
                }

                // NVIDIA's own way to Frame Generation, for the cards that have it.
                if dlss_install::FRAME_GENERATION.usable(&self.hw) && !self.hw.streamline_present {
                    ui.separator();
                    ui.label(text(t.streamline));
                    ui.horizontal_wrapped(|ui| {
                        if steel_button(ui, "NVIDIA Streamline ↗").on_hover_text(NVIDIA_STREAMLINE_URL).clicked() {
                            open_with_shell(NVIDIA_STREAMLINE_URL);
                        }
                        let folder = self.cfg.resolved_runtime_root().join("streamline");
                        let label = t.open_folder.replace("dlss", "streamline");
                        if steel_button(ui, &label).on_hover_text(folder.to_string_lossy()).clicked() {
                            open = Some(folder);
                        }
                    });
                }
                ui.add_space(4.0);
                close |= steel_button(ui, strings(self.lang).btn_close).clicked();
            });

        if install && popup.accepted {
            self.trigger_dlss_install(ctx.clone());
        }
        if let Some(folder) = open {
            self.open_own_folder(&folder);
        }
        if recheck {
            self.refresh_probe();
        }
        if use_dlss {
            self.gfx.upscaler = "dlss".to_owned();
            self.cfg.active_preset = None;
            let _ = self.save_all();
        }
        // All this came after the picture was drawn.
        if recheck || use_dlss || close {
            ctx.request_repaint();
        }
        // A download goes on without the popup, which shows it again when it is opened.
        self.dlss_popup = (!close).then_some(popup);
    }

    fn pick_import_source(&mut self) {
        // The import checks settings.ini's keys against the card.
        if self.probe_pending() {
            return;
        }
        let Some(picked) = rfd::FileDialog::new()
            .set_title("Select another Legend / larp installation (read-only)")
            .pick_folder()
        else {
            return;
        };
        let targets = ImportTargets::for_config(&self.cfg);
        match scan_source(&picked, &self.cfg.resolved_title_id(), &targets) {
            Ok(plan) => self.import_dialog = Some(ImportDialog::Review(plan)),
            Err(e) => self.set_status(format!("Import: {e:#}"), true),
        }
    }

    fn draw_import_modal(&mut self, ctx: &egui::Context) {
        let Some(mut dialog) = self.import_dialog.take() else {
            return;
        };
        let mut keep_open = true;
        let mut run_import = false;
        let known = !self.probe_pending();
        egui::Window::new("Import Saves & Settings")
            .collapsible(false)
            .resizable(false)
            .anchor(egui::Align2::CENTER_CENTER, Vec2::ZERO)
            .default_width(600.0)
            .show(ctx, |ui| match &mut dialog {
                ImportDialog::Review(plan) => {
                    let from = plan.source_title_dir.as_deref().unwrap_or(&plan.source_root);
                    ui.add(
                        egui::Label::new(
                            egui::RichText::new(format!("From: {}", from.display()))
                                .size(12.5)
                                .color(TEXT_PRIMARY),
                        )
                        .truncate(),
                    )
                    .on_hover_text(from.display().to_string());
                    ui.add_space(6.0);
                    for item in &mut plan.items {
                        ui.checkbox(
                            &mut item.selected,
                            egui::RichText::new(item.kind.label())
                                .size(12.5)
                                .strong()
                                .color(TEXT_PRIMARY),
                        )
                        .on_hover_text(format!("{}\n→ {}", item.source.display(), item.target.display()));
                        ui.indent(item.kind.label(), |ui| {
                            ui.add(
                                egui::Label::new(
                                    egui::RichText::new(format!(
                                        "{} → {}",
                                        item.summary(),
                                        item.target.display()
                                    ))
                                    .size(11.0)
                                    .color(if item.target_exists { AMIGA_AMBER } else { TEXT_MUTED }),
                                )
                                .truncate(),
                            )
                            .on_hover_text(item.target.display().to_string());
                        });
                    }
                    ui.add_space(8.0);
                    callout_banner(
                        ui,
                        LedStatus::Info,
                        "The source is only read. Files that would be replaced are copied to data\\backups\\import-<time>\\ and verified first; saves are merged (nothing is deleted).",
                    );
                    ui.add_space(10.0);
                    ui.horizontal(|ui| {
                        let ready = plan.any_selected() && known;
                        if amber_cta_button(ui, "Import (Backup)", ready).clicked() && ready {
                            run_import = true;
                        }
                        if steel_button(ui, "Cancel").clicked() {
                            keep_open = false;
                        }
                    });
                }
                ImportDialog::Done(report) => {
                    callout_banner(
                        ui,
                        LedStatus::Ok,
                        &format!("Imported: {}", report.imported.join(" · ")),
                    );
                    ui.add_space(6.0);
                    match &report.backup_dir {
                        Some(dir) => {
                            ui.add(
                                egui::Label::new(
                                    egui::RichText::new(format!(
                                        "Backup ({} file(s)): {}",
                                        report.backed_up_files,
                                        dir.display()
                                    ))
                                    .size(11.5)
                                    .color(TEXT_SECONDARY),
                                )
                                .truncate(),
                            )
                            .on_hover_text(dir.display().to_string());
                            if steel_button(ui, "Open Backup Folder").clicked() {
                                open_with_shell(&dir.to_string_lossy());
                            }
                        }
                        None => {
                            ui.label(
                                egui::RichText::new("Nothing existed yet, so nothing needed a backup.")
                                    .size(11.5)
                                    .color(TEXT_SECONDARY),
                            );
                        }
                    }
                    if !report.notes.is_empty() {
                        ui.add_space(6.0);
                        egui::ScrollArea::vertical().max_height(140.0).show(ui, |ui| {
                            for note in &report.notes {
                                ui.label(egui::RichText::new(note).size(11.0).color(TEXT_MUTED));
                            }
                        });
                    }
                    ui.add_space(10.0);
                    if steel_button(ui, "Close").clicked() {
                        keep_open = false;
                    }
                }
            });

        if run_import && let ImportDialog::Review(plan) = &dialog {
            let targets = ImportTargets::for_config(&self.cfg);
            match apply_import(plan, &targets, &self.hw, &self.cfg) {
                Ok(report) => {
                    self.reload_ini_from_disk();
                    let backup = report
                        .backup_dir
                        .as_ref()
                        .map_or_else(String::new, |d| format!(" · backup: {}", d.display()));
                    self.set_status(format!("Import complete{backup}"), false);
                    dialog = ImportDialog::Done(report);
                }
                Err(e) => {
                    self.set_status(format!("Import failed: {e:#}"), true);
                    keep_open = false;
                }
            }
        }
        if keep_open {
            self.import_dialog = Some(dialog);
        }
    }

    fn draw_cleanup_modal(&mut self, ctx: &egui::Context) {
        let Some(mut dialog) = self.cleanup_dialog.take() else {
            return;
        };
        let mut keep_open = true;
        let mut run_cleanup = false;
        let known = !self.probe_pending();

        egui::Window::new("Clean settings.ini (Backup First)")
            .collapsible(false)
            .resizable(false)
            .anchor(egui::Align2::CENTER_CENTER, Vec2::ZERO)
            .default_width(600.0)
            .show(ctx, |ui| match &mut dialog {
                SettingsCleanupDialog::Review => {
                    ui.add(
                        egui::Label::new(
                            egui::RichText::new(format!("File: {}", self.ini_path.display()))
                                .size(12.0)
                                .color(TEXT_PRIMARY),
                        )
                        .truncate(),
                    )
                    .on_hover_text(self.ini_path.display().to_string());
                    ui.add_space(6.0);

                    if !self.settings_audit.unknown_keys.is_empty() {
                        ui.label(
                            egui::RichText::new(format!(
                                "• {} unknown key(s) from another build:",
                                self.settings_audit.unknown_keys.len()
                            ))
                            .size(12.0)
                            .strong()
                            .color(LED_WARN),
                        );
                        let preview = preview_slice(&self.settings_audit.unknown_keys, 12);
                        ui.indent("cleanup_unknown_keys", |ui| {
                            ui.add(
                                egui::Label::new(
                                    egui::RichText::new(preview)
                                        .size(11.0)
                                        .monospace()
                                        .color(TEXT_SECONDARY),
                                )
                                .wrap(),
                            );
                        });
                    }
                    if !self.settings_audit.low_vram_risky_overrides.is_empty() {
                        ui.add_space(4.0);
                        ui.label(
                            egui::RichText::new(format!(
                                "• {} risky <=8 GB texture/VRAM override(s):",
                                self.settings_audit.low_vram_risky_overrides.len()
                            ))
                            .size(12.0)
                            .strong()
                            .color(LED_WARN),
                        );
                        let preview = preview_slice(&self.settings_audit.low_vram_risky_overrides, 12);
                        ui.indent("cleanup_low_vram_keys", |ui| {
                            ui.add(
                                egui::Label::new(
                                    egui::RichText::new(preview)
                                        .size(11.0)
                                        .monospace()
                                        .color(TEXT_SECONDARY),
                                )
                                .wrap(),
                            );
                        });
                    }
                    if !self.settings_audit.untested_overrides.is_empty() {
                        ui.add_space(4.0);
                        ui.label(
                            egui::RichText::new(format!(
                                "• {} non-default [untested] override(s) will reset to defaults.",
                                self.settings_audit.untested_overrides.len()
                            ))
                            .size(11.5)
                            .color(TEXT_SECONDARY),
                        );
                    }

                    ui.add_space(8.0);
                    callout_banner(
                        ui,
                        LedStatus::Info,
                        "Your current settings.ini is copied to data\\backups\\settings-cleanup-<time>\\ and byte-verified before anything is written.",
                    );
                    ui.add_space(10.0);
                    ui.horizontal(|ui| {
                        // The Stability Guard's repairs need the card.
                        if amber_cta_button(ui, "Clean (Backup)", known).clicked() && known {
                            run_cleanup = true;
                        }
                        if steel_button(ui, "Ignore").clicked() {
                            self.settings_audit_dismissed = true;
                            keep_open = false;
                        }
                        if steel_button(ui, "Cancel").clicked() {
                            keep_open = false;
                        }
                    });
                }
                SettingsCleanupDialog::Done(report) => {
                    let removed = report.removed_unknown.len() + report.removed_untested.len();
                    callout_banner(
                        ui,
                        LedStatus::Ok,
                        &format!(
                            "Cleaned settings.ini: kept {} valid, removed {} foreign/untested, {} Guard repair(s).",
                            report.kept.len(),
                            removed,
                            report.repairs.len()
                        ),
                    );
                    ui.add_space(6.0);
                    if let Some(dir) = &report.backup_dir {
                        ui.add(
                            egui::Label::new(
                                egui::RichText::new(format!("Verified backup: {}", dir.display()))
                                    .size(11.5)
                                    .color(TEXT_SECONDARY),
                            )
                            .truncate(),
                        )
                        .on_hover_text(dir.display().to_string());
                        ui.add_space(4.0);
                        if steel_button(ui, "Open Backup Folder").clicked() {
                            open_with_shell(&dir.to_string_lossy());
                        }
                    }
                    ui.add_space(10.0);
                    if steel_button(ui, "Close").clicked() {
                        keep_open = false;
                    }
                }
            });

        if run_cleanup {
            let targets = ImportTargets::for_config(&self.cfg);
            let mut next_cfg = self.cfg.clone();
            match clean_settings_ini_with_backup(&self.ini_path, &targets, &self.hw, &mut next_cfg)
            {
                Ok((cleaned, report)) => {
                    self.cfg = next_cfg;
                    if let Err(e) = self.cfg.save(&self.cfg_path) {
                        self.set_status(format!("settings.ini cleaned, save failed: {e}"), true);
                    } else {
                        self.set_status("Cleaned settings.ini safely (verified backup created).", false);
                    }
                    self.gfx = GraphicsSettings::from_ini(&cleaned);
                    self.ini_read = cleaned.clone();
                    self.ini = cleaned;
                    self.preset_unsaved = None;
                    self.dirty_settings = false;
                    self.settings_audit_dismissed = false;
                    self.refresh_probe();
                    dialog = SettingsCleanupDialog::Done(report);
                }
                Err(e) => {
                    self.set_status(format!("settings.ini cleanup refused: {e:#}"), true);
                    keep_open = false;
                }
            }
        }

        if keep_open {
            self.cleanup_dialog = Some(dialog);
        }
    }

    fn draw_confirm_clear_modal(&mut self, ctx: &egui::Context) {
        let Some(kind) = self.confirm_clear else {
            return;
        };
        let (title, target_dir, expected_leaf) = match kind {
            ConfirmClearKind::Shaders => (
                "Confirm Clear Shader Cache",
                self.hw.cache.shaders_dir.clone(),
                "shaders",
            ),
            ConfirmClearKind::Pipelines => (
                "Confirm Clear Pipeline Cache",
                self.hw.cache.pipelines_dir.clone(),
                "pipelines",
            ),
        };

        let mut close_modal = false;
        egui::Window::new(title)
            .collapsible(false)
            .resizable(false)
            .anchor(egui::Align2::CENTER_CENTER, Vec2::ZERO)
            .fixed_size(Vec2::new(460.0, 175.0))
            .show(ctx, |ui| {
                ui.label(
                    egui::RichText::new(format!(
                        "Remove all cached files inside:\n{}",
                        target_dir.display()
                    ))
                    .size(12.5)
                    .color(TEXT_PRIMARY),
                );
                ui.add_space(8.0);
                callout_banner(
                    ui,
                    LedStatus::Info,
                    "Your saves, settings.ini, and read-only game directory will NOT be touched.",
                );
                ui.add_space(12.0);
                ui.horizontal(|ui| {
                    if danger_button(ui, "Yes, Clear Cache").clicked() {
                        match clear_cache_dir_safely(
                            &target_dir,
                            expected_leaf,
                            self.cfg.valid_game_exe().as_deref(),
                        ) {
                            Ok(removed) => {
                                self.refresh_probe();
                                self.set_status(
                                    format!("Cleared {removed} cached file(s)."),
                                    false,
                                );
                            }
                            Err(e) => {
                                self.set_status(format!("Cache clear refused: {e:#}"), true);
                            }
                        }
                        close_modal = true;
                    }
                    if steel_button(ui, "Cancel").clicked() {
                        close_modal = true;
                    }
                });
            });

        if close_modal {
            self.confirm_clear = None;
        }
    }

    /// Draws every panel of one frame and returns how far (in points) the active
    /// page's content reaches past the canvas (`0.0` = fits with zero clipping).
    fn draw_frame(&mut self, ctx: &egui::Context) -> f32 {
        // 1. Persistent bottom action bar across full width
        egui::TopBottomPanel::bottom("legend_bottom_bar")
            .exact_height(60.0)
            .frame(
                egui::Frame::new()
                    .fill(BOTTOM_BAR_BG)
                    .inner_margin(Margin::symmetric(18, 11))
                    .stroke(Stroke::new(1.0_f32, BEVEL_HIGHLIGHT)),
            )
            .show(ctx, |ui| {
                // Legend signature: thin Vice-sunset line along the top of the action bar.
                let panel = ui.clip_rect();
                paint_sunset_line(
                    ui.painter(),
                    Rect::from_min_size(panel.min, Vec2::new(panel.width(), 2.0)),
                );
                self.draw_bottom_bar(ui, ctx);
            });

        // 2. Calm Obsidian left navigation rail
        egui::SidePanel::left("legend_sidebar")
            .exact_width(SIDEBAR_WIDTH)
            .resizable(false)
            .frame(
                egui::Frame::new()
                    .fill(SIDEBAR_BG)
                    .inner_margin(Margin::ZERO)
                    .stroke(Stroke::new(1.0_f32, BEVEL_HIGHLIGHT)),
            )
            .show(ctx, |ui| {
                self.draw_sidebar(ui);
            });

        // 3. Spacious central content panel
        let mut overflow = 0.0_f32;
        egui::CentralPanel::default()
            .frame(
                egui::Frame::new()
                    .fill(CANVAS_BG)
                    .inner_margin(Margin::symmetric(22, 16)),
            )
            .show(ctx, |ui| {
                let space = ui.max_rect();
                match self.tab {
                    Tab::Play => self.draw_play_tab(ui),
                    Tab::Graphics => self.draw_graphics_tab(ui),
                    Tab::Saves => self.draw_saves_tab(ui),
                    Tab::System => self.draw_system_tab(ui),
                    Tab::LogsUpdates => self.draw_logs_updates_tab(ui, ctx),
                }
                let used = ui.min_rect();
                overflow = (used.bottom() - space.bottom())
                    .max(used.right() - space.right())
                    .max(0.0);
            });

        self.draw_dlss_popup(ctx);
        self.draw_preset_help_modal(ctx);
        self.draw_confirm_clear_modal(ctx);
        self.draw_import_modal(ctx);
        self.draw_cleanup_modal(ctx);
        overflow
    }
}

impl eframe::App for LegendApp {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        self.poll_background_results();
        let _ = self.draw_frame(ctx);

        if let Ok(guard) = self.install_state.lock()
            && matches!(*guard, InstallState::Working { .. })
        {
            ctx.request_repaint_after(std::time::Duration::from_millis(80));
        }
        if self.dlss_work.running() {
            ctx.request_repaint_after(std::time::Duration::from_millis(80));
        }
    }

    fn on_exit(&mut self, _gl: Option<&eframe::glow::Context>) {
        self.dlss_work.close();
        if self.dirty_settings {
            if self.unread_ini_there() {
                let _ = self.cfg.save(&self.cfg_path);
            } else {
                let _ = self.save_all();
            }
        }
    }
}

fn summary_row(ui: &mut Ui, label: &str, value: &str) {
    ui.label(egui::RichText::new(label).size(11.5).color(TEXT_SECONDARY));
    ui.add(
        egui::Label::new(
            egui::RichText::new(value)
                .size(11.5)
                .strong()
                .color(TEXT_PRIMARY),
        )
        .wrap(),
    );
    ui.end_row();
}

/// A summary row whose value stays on one line (truncated, full text on hover).
fn summary_line(ui: &mut Ui, label: &str, value: &str) {
    ui.label(egui::RichText::new(label).size(11.5).color(TEXT_SECONDARY));
    ui.add(
        egui::Label::new(
            egui::RichText::new(value)
                .size(11.5)
                .strong()
                .color(TEXT_PRIMARY),
        )
        .truncate(),
    )
    .on_hover_text(value);
    ui.end_row();
}

fn managed_path_row(ui: &mut Ui, label: &str, resolved: &str) {
    ui.label(
        egui::RichText::new(label)
            .size(11.5)
            .strong()
            .color(TEXT_PRIMARY),
    );
    ui.add_space(2.0);
    egui::Frame::new()
        .fill(CANVAS_BG)
        .corner_radius(CornerRadius::same(5))
        .inner_margin(Margin::symmetric(8, 5))
        .stroke(Stroke::new(1.0_f32, BEVEL_HIGHLIGHT))
        .show(ui, |ui| {
            ui.set_min_width(ui.available_width());
            ui.add(
                egui::Label::new(
                    egui::RichText::new(resolved)
                        .size(11.0)
                        .monospace()
                        .color(TEXT_SECONDARY),
                )
                .truncate(),
            )
            .on_hover_text(resolved);
        });
    ui.add_space(6.0);
}

fn preview_slice(items: &[String], max_items: usize) -> String {
    if items.is_empty() || max_items == 0 {
        return String::new();
    }
    let shown = items.len().min(max_items);
    let mut out = items[..shown].join(", ");
    if items.len() > shown {
        out.push_str(&format!(" (+{} more)", items.len() - shown));
    }
    out
}

fn load_texture(ctx: &egui::Context, name: &str, png_bytes: &[u8]) -> Option<TextureHandle> {
    let (w, h, rgba) = decode_png_rgba(png_bytes).ok()?;
    let image = ColorImage::from_rgba_unmultiplied([w as usize, h as usize], &rgba);
    Some(ctx.load_texture(name, image, TextureOptions::LINEAR))
}

#[cfg(test)]
mod layout_tests {
    use super::*;
    use crate::theme::{DESIGN_HEIGHT, DESIGN_WIDTH};

    const GIB: u64 = 1024 * 1024 * 1024;

    impl LegendApp {
        /// An app with no disk, network or texture state, for headless layout checks.
        fn for_layout_test(
            cfg: LauncherConfig,
            gfx: GraphicsSettings,
            hw: HardwareProbe,
            lang: UiLang,
        ) -> Self {
            Self {
                tab: Tab::Play,
                gfx_view: GfxView::Settings,
                lang,
                cfg,
                cfg_path: PathBuf::from("legend-launcher.layout-test.json"),
                ini: SettingsIniFile::default(),
                ini_read: SettingsIniFile::default(),
                ini_path: PathBuf::from(r"C:\Legend\data\7952987A\settings.ini"),
                gfx,
                preset_unsaved: None,
                adapter: Some(AdapterProbe::of(&hw)),
                hw,
                opti: OptiScan::default(),
                probe: ProbeState::Ready,
                probe_number: 0,
                probe_slot: Arc::default(),
                probe_made_for: None,
                startup: None,
                dirty_settings: true,
                status_line: "Stability Guard auto-repaired 3 setting(s) — layout test status line."
                    .to_owned(),
                status_is_error: false,
                icon_tex: None,
                update_state: Arc::new(Mutex::new(UpdateCheckState::Idle)),
                install_state: Arc::new(Mutex::new(InstallState::Idle)),
                install_progress_bytes: Arc::new(AtomicU64::new(0)),
                dlss_popup: None,
                dlss_work: Arc::default(),
                zip_logs_running: Arc::new(AtomicBool::new(false)),
                zip_logs_result: Arc::new(Mutex::new(None)),
                preview_intro_active: Arc::new(AtomicBool::new(false)),
                confirm_clear: None,
                import_dialog: None,
                settings_audit: SettingsIniAudit::default(),
                settings_audit_dismissed: false,
                cleanup_dialog: None,
                preset_help: None,
                nv_heap_pending: false,
                pending_launch: Arc::new(Mutex::new(None)),
            }
        }
    }

    fn render_for_test(
        app: &mut LegendApp,
        tab: Tab,
        system_fonts: bool,
        screen_size: Vec2,
        zoom: f32,
    ) -> (f32, egui::FullOutput) {
        let ctx = egui::Context::default();
        if system_fonts {
            crate::theme::install_system_fonts(&ctx);
        }
        apply_workbench_style(&ctx);
        if (zoom - 1.0).abs() > 0.001 {
            ctx.set_zoom_factor(zoom);
        }
        app.tab = tab;
        let mut worst = 0.0_f32;
        let mut last_output = egui::FullOutput::default();
        for _ in 0..3 {
            let input = egui::RawInput {
                screen_rect: Some(Rect::from_min_size(Pos2::ZERO, screen_size)),
                ..Default::default()
            };
            last_output = ctx.run(input, |ctx| worst = app.draw_frame(ctx));
        }
        (worst, last_output)
    }

    fn overflow_of(app: &mut LegendApp, tab: Tab, system_fonts: bool) -> f32 {
        render_for_test(
            app,
            tab,
            system_fonts,
            Vec2::new(DESIGN_WIDTH, DESIGN_HEIGHT),
            1.0,
        )
        .0
    }

    fn collect_text_rects(shapes: &[egui::epaint::ClippedShape]) -> Vec<(String, Rect, Rect)> {
        fn walk(shape: &egui::epaint::Shape, clip: Rect, out: &mut Vec<(String, Rect, Rect)>) {
            match shape {
                egui::epaint::Shape::Text(t) => {
                    out.push((t.galley.text().to_owned(), t.visual_bounding_rect(), clip));
                }
                egui::epaint::Shape::Vec(list) => {
                    for s in list {
                        walk(s, clip, out);
                    }
                }
                _ => {}
            }
        }
        let mut out = Vec::new();
        for cs in shapes {
            walk(&cs.shape, cs.clip_rect, &mut out);
        }
        out
    }

    fn nvidia_missing_dlls(vram_gib: u64) -> HardwareProbe {
        HardwareProbe {
            gpu_name: "NVIDIA GeForce RTX 4080".to_owned(),
            gpu_vendor: GpuVendor::Nvidia,
            vram_bytes: vram_gib * GIB,
            ram_bytes: 32 * GIB,
            os_build: 26100,
            monitor_width: 3440,
            monitor_height: 1440,
            monitor_hz: 144,
            nvidia_shader_heap_mb: Some(None),
            nvidia_heap_can_install: true,
            agility_sdk_version: Some(620),
            fsr_present: true,
            ..HardwareProbe::default()
        }
    }

    #[test]
    fn heap_guard_stops_on_cancel_error_or_ineffective_repair_and_can_retry() {
        let mut app = LegendApp::for_layout_test(
            LauncherConfig::default(),
            GraphicsSettings::default(),
            nvidia_missing_dlls(16),
            UiLang::De,
        );
        let unused = |_: &mut LegendApp| panic!("unexpected readback");
        let no_prompt = |_: &LegendApp| panic!("unexpected repair");
        assert!(!app.check_nv_heap(|_| Ok(false), unused));
        assert!(app.status_is_error);
        assert!(!app.check_nv_heap(|_| anyhow::bail!("test"), unused));
        assert!(!app.check_nv_heap(|_| Ok(true), |_| {}));
        assert!(!app.check_nv_heap(|_| Ok(true), |a| a.hw.nvidia_shader_heap_mb = None));
        assert!(!app.check_nv_heap(no_prompt, unused));
        app.hw.nvidia_shader_heap_mb = Some(None);
        app.hw.nvidia_heap_can_install = false;
        assert!(!app.check_nv_heap(no_prompt, unused));
        app.hw.nvidia_heap_can_install = true;
        assert!(app.check_nv_heap(|_| Ok(true), |a| a.hw.nvidia_shader_heap_mb = Some(Some(2048))));
        assert!(!app.status_is_error);
        assert!(app.check_nv_heap(no_prompt, unused));
    }

    fn worst_case_profiles() -> Vec<(&'static str, HardwareProbe)> {
        vec![
            ("nvidia-16gb-no-dlss", nvidia_missing_dlls(16)),
            ("nvidia-8gb-no-dlss", nvidia_missing_dlls(8)),
            (
                "nvidia-32gb-blackwell-full",
                HardwareProbe {
                    gpu_name: "NVIDIA GeForce RTX 5090".to_owned(),
                    dlss_present: true,
                    dlss_fg_present: true,
                    streamline_present: true,
                    hags: Some(true),
                    ..nvidia_missing_dlls(32)
                },
            ),
            (
                "amd-8gb",
                HardwareProbe {
                    gpu_name: "AMD Radeon RX 7600".to_owned(),
                    gpu_vendor: GpuVendor::Amd,
                    vram_bytes: 8 * GIB,
                    ram_bytes: 16 * GIB,
                    os_build: 19045,
                    monitor_width: 2560,
                    monitor_height: 1440,
                    monitor_hz: 60,
                    fsr_present: true,
                    ..HardwareProbe::default()
                },
            ),
        ]
    }

    #[test]
    fn every_tab_fits_the_design_canvas_without_scrollbars_on_worst_case_hardware() {
        let current_exe = std::env::current_exe()
            .map(|p| p.to_string_lossy().into_owned())
            .unwrap_or_default();
        let mut failures = Vec::new();
        for system_fonts in [false, true] {
            let font_tag = if system_fonts { "sysfont" } else { "builtin" };
            for lang in UiLang::ALL {
                for (name, hw) in worst_case_profiles() {
                    for banner in [false, true] {
                        // Test both first-run setup mode (empty game_exe) and ready dashboard mode
                        for (mode_name, game_exe) in [("setup", String::new()), ("ready", current_exe.clone())] {
                            let cfg = LauncherConfig {
                                game_exe,
                                unlock_1440p_low_vram: banner,
                                hdr10: true,
                                skip_game_intro: true,
                                disable_dof: true,
                                ray_reconstruction: banner,
                                active_preset: Some(HardwarePreset::AutoRecommended),
                                cache_dir: r"D:\Games\Portable Applications\Legend\High Performance SSD\Shader and Pipeline Cache\Long Storage Path\User Profile\cache".to_owned(),
                                ..LauncherConfig::default()
                            };
                            let mut app = LegendApp::for_layout_test(
                                cfg,
                                GraphicsSettings::default(),
                                hw.clone(),
                                lang,
                            );
                            if banner {
                                // Worst-case OptiScaler card: active NR build, OptiFG, old driver, all conflicts.
                                app.opti = OptiScan {
                                    state: OptiState::Active,
                                    variant: OptiVariant::NeuralRendering,
                                    proxy: Some("dxgi.dll".to_owned()),
                                    active_proxies: crate::optiscaler::PROXY_NAMES.iter().map(|p| (*p).to_owned()).collect(),
                                    ini: Some(PathBuf::from(r"C:\Legend\OptiScaler.ini")),
                                    optifg_on: true,
                                    nr_supported: true,
                                    nr_enabled: false,
                                    nr_runtime_present: false,
                                    nr_runtime_misplaced: Some(PathBuf::from(r"C:\Legend\nvngx.dll_dlssnr.dll")),
                                    nvidia_driver: Some(59_649),
                                    foreign_d3d12core: Some(PathBuf::from(r"C:\Legend\D3D12Core.dll")),
                                    misplaced: vec![PathBuf::from(r"C:\Legend\dlss"), PathBuf::from(r"C:\Games\GTA6")],
                                };
                                app.settings_audit = SettingsIniAudit {
                                    unknown_keys: vec![
                                        "upscaler_sharpener".to_owned(),
                                        "ray_reconstruction".to_owned(),
                                        "weather_fix".to_owned(),
                                    ],
                                    untested_overrides: vec![
                                        "people_texture_limit".to_owned(),
                                        "deepsurface_quality".to_owned(),
                                    ],
                                    low_vram_risky_overrides: if hw.is_low_vram_gpu() {
                                        vec![
                                            "people_texture_limit".to_owned(),
                                            "deepsurface_quality".to_owned(),
                                        ]
                                    } else {
                                        Vec::new()
                                    },
                                };
                                *app.update_state.lock().unwrap() =
                                    UpdateCheckState::UpdateAvailable(ReleaseInfo {
                                        tag: "v9.9.9".to_owned(),
                                        version: crate::updater::SemVer::parse("9.9.9").unwrap(),
                                        html_url: REPO_URL.to_owned(),
                                        notes: "Sample release notes.".to_owned(),
                                        zip_asset: None,
                                        checksum_asset: None,
                                    });
                            }
                            let tabs: &[Tab] = if mode_name == "setup" {
                                &[Tab::Play]
                            } else {
                                &Tab::ALL
                            };
                            for &tab in tabs {
                                let views: &[GfxView] = if tab == Tab::Graphics {
                                    &[GfxView::Settings, GfxView::Upscalers]
                                } else {
                                    &[GfxView::Settings]
                                };
                                for &view in views {
                                    app.gfx_view = view;
                                    let overflow = overflow_of(&mut app, tab, system_fonts);
                                    if overflow > 0.5 {
                                        failures.push(format!(
                                            "{font_tag} {:?} {name} {mode_name} banner={banner} {tab:?}/{view:?}: {overflow:.1} pt",
                                            lang
                                        ));
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        assert!(
            failures.is_empty(),
            "content clipped past the canvas:\n{}",
            failures.join("\n")
        );
    }

    /// Every preset's tile shows its whole name left of its own button, on the Play page with and
    /// without a game chosen, in every language and with both fonts.
    #[test]
    fn preset_names_never_run_into_their_buttons() {
        let exe = std::env::current_exe().unwrap().to_string_lossy().into_owned();
        for system_fonts in [false, true] {
            for lang in UiLang::ALL {
                for game_exe in [String::new(), exe.clone()] {
                    let cfg = LauncherConfig {
                        game_exe,
                        active_preset: Some(HardwarePreset::HighQualitySeriesX1440p),
                        ..LauncherConfig::default()
                    };
                    let mut app = LegendApp::for_layout_test(cfg, GraphicsSettings::default(), nvidia_missing_dlls(16), lang);
                    let size = Vec2::new(DESIGN_WIDTH, DESIGN_HEIGHT);
                    let (_, out) = render_for_test(&mut app, Tab::Play, system_fonts, size, 1.0);
                    let texts = collect_text_rects(&out.shapes);
                    let s = strings(lang);
                    let buttons: Vec<Rect> = texts
                        .iter()
                        .filter(|(t, _, _)| t == s.btn_apply || t == s.badge_active)
                        .map(|(_, r, _)| *r)
                        .collect();
                    assert_eq!(buttons.len(), 3);
                    for preset in HardwarePreset::QUICK {
                        // (The active preset's name also stands in the overview beside the tiles.)
                        let placed = texts.iter().filter(|(t, _, _)| t == preset.title()).any(|(_, name, _)| {
                            let own = buttons
                                .iter()
                                .filter(|b| (b.center().y - name.center().y).abs() < 6.0 && b.center().x > name.left())
                                .min_by(|a, b| a.left().total_cmp(&b.left()));
                            own.is_some_and(|b| name.right() + 8.0 < b.left())
                        });
                        assert!(
                            placed,
                            "{lang:?} system fonts {system_fonts}: {} at {:?}, buttons {buttons:?}",
                            preset.title(),
                            texts.iter().filter(|(t, _, _)| t == preset.title()).map(|(_, r, _)| *r).collect::<Vec<_>>()
                        );
                    }
                }
            }
        }
    }

    #[test]
    fn windows_fonts_keep_graphics_actions_visible_and_play_header_non_overlapping() {
        let current_exe = std::env::current_exe()
            .map(|p| p.to_string_lossy().into_owned())
            .unwrap_or_default();
        let (zoom, [init_w, init_h]) = crate::theme::compute_responsive_scale(2560.0, 1440.0, 1.0);
        let screen_pts = Vec2::new(init_w / zoom, init_h / zoom);
        let hw = HardwareProbe {
            gpu_name: "NVIDIA GeForce RTX 4080".to_owned(),
            dlss_present: true,
            dlss_fg_present: true,
            streamline_present: true,
            hags: Some(true),
            ..nvidia_missing_dlls(16)
        };

        for lang in UiLang::ALL {
            let s = strings(lang);
            let share = share_strings(lang);
            let cfg = LauncherConfig {
                game_exe: current_exe.clone(),
                active_preset: Some(HardwarePreset::AutoRecommended),
                ..LauncherConfig::default()
            };
            let mut app = LegendApp::for_layout_test(cfg, GraphicsSettings::default(), hw.clone(), lang);

            // 1. Graphics -> Settings: all 4 action buttons visible on one row within clip rect.
            app.gfx_view = GfxView::Settings;
            let (overflow, out) = render_for_test(&mut app, Tab::Graphics, true, screen_pts, zoom);
            assert!(
                overflow <= 0.5,
                "{lang:?} Graphics/Settings overflowed by {overflow:.1} pt at 1440p zoom"
            );
            let texts = collect_text_rects(&out.shapes);
            let find_exact = |needle: &str| {
                texts
                    .iter()
                    .find(|(t, _, _)| t == needle)
                    .copied_or_clone(needle, lang)
            };
            let (reset_r, reset_clip) = find_exact(s.gfx_reset_auto);
            let (reload_r, reload_clip) = find_exact(s.gfx_reload);
            let (share_r, share_clip) = find_exact(share.menu);
            let (save_r, save_clip) = find_exact(s.gfx_save_ini);
            for (name, r, clip) in [
                ("reset", reset_r, reset_clip),
                ("reload", reload_r, reload_clip),
                ("share", share_r, share_clip),
                ("save", save_r, save_clip),
            ] {
                assert!(
                    r.top() >= clip.top() - 0.5
                        && r.bottom() <= clip.bottom() + 0.5
                        && r.left() >= clip.left() - 0.5
                        && r.right() <= clip.right() + 0.5,
                    "{lang:?} Graphics {name} button clipped: rect={r:?} clip={clip:?}"
                );
            }
            assert!(
                (save_r.center().y - reset_r.center().y).abs() < 6.0,
                "{lang:?} Graphics action bar wrapped onto two rows: reset={reset_r:?} save={save_r:?}"
            );
            assert!(
                reset_r.right() < reload_r.left()
                    && reload_r.right() < share_r.left()
                    && share_r.right() < save_r.left(),
                "{lang:?} Graphics action buttons overlapped: reset={reset_r:?} reload={reload_r:?} share={share_r:?} save={save_r:?}"
            );

            // 2. Ready Play header: verified badge must stay inside clip rect and never overlap Change.
            let (play_overflow, play_out) =
                render_for_test(&mut app, Tab::Play, true, screen_pts, zoom);
            assert!(
                play_overflow <= 0.5,
                "{lang:?} Play ready overflowed by {play_overflow:.1} pt at 1440p zoom"
            );
            let play_texts = collect_text_rects(&play_out.shapes);
            let (change_r, change_clip) = play_texts
                .iter()
                .find(|(t, _, _)| t == s.play_change_btn)
                .map(|(_, r, c)| (*r, *c))
                .unwrap_or_else(|| panic!("{lang:?} missing play_change_btn"));
            let (badge_r, badge_clip) = play_texts
                .iter()
                .find(|(t, _, _)| t.starts_with("✓ "))
                .map(|(_, r, c)| (*r, *c))
                .unwrap_or_else(|| panic!("{lang:?} missing verified game badge"));
            assert!(
                change_r.right() <= change_clip.right() + 0.5
                    && badge_r.right() <= badge_clip.right() + 0.5,
                "{lang:?} Play header exceeded clip rect: badge={badge_r:?}({badge_clip:?}) change={change_r:?}({change_clip:?})"
            );
            assert!(
                badge_r.right() < change_r.left(),
                "{lang:?} Play verified badge overlapped Change button: badge={badge_r:?} change={change_r:?}"
            );
        }
    }

    /// The switch, its note and, where the library is missing, the folder's button are drawn in every
    /// language with both fonts, inside the card, and the Play page says what the next start takes.
    #[test]
    fn ray_reconstruction_says_what_it_needs_in_every_language() {
        let exe = std::env::current_exe().unwrap().to_string_lossy().into_owned();
        let rtx = HardwareProbe { dlss_present: true, dlss_rr_present: true, ..nvidia_missing_dlls(16) };
        let missing = HardwareProbe { dlss_rr_present: false, ..rtx.clone() };
        let amd = HardwareProbe { gpu_name: "AMD Radeon RX 7900 XTX".to_owned(), gpu_vendor: GpuVendor::Amd, ..rtx.clone() };
        let size = Vec2::new(DESIGN_WIDTH, DESIGN_HEIGHT);
        for system_fonts in [false, true] {
            for lang in UiLang::ALL {
                let r = rr_strings(lang);
                for (hw, upscaler, note, summary) in [
                    (&rtx, "dlss", r.ready, Some("· Ray Reconstruction".to_owned())),
                    (&missing, "dlss", r.file_missing, Some(format!("· Ray Reconstruction: {}", r.summary_missing))),
                    (&rtx, "fsr", r.needs_dlss, None),
                    (&amd, "fsr", r.needs_rtx, None),
                ] {
                    for on in [false, true] {
                        let cfg = LauncherConfig { game_exe: exe.clone(), ray_reconstruction: on, ..LauncherConfig::default() };
                        let gfx = GraphicsSettings { upscaler: upscaler.to_owned(), ..GraphicsSettings::default() };
                        let mut app = LegendApp::for_layout_test(cfg, gfx, hw.clone(), lang);
                        app.gfx_view = GfxView::Upscalers;
                        let (overflow, out) = render_for_test(&mut app, Tab::Graphics, system_fonts, size, 1.0);
                        assert!(overflow <= 0.5, "{lang:?} {note}: {overflow:.1} pt");
                        let texts = collect_text_rects(&out.shapes);
                        for needle in [r.label, r.experimental, note] {
                            let (rect, clip) = texts.iter().find(|(t, _, _)| t == needle).copied_or_clone(needle, lang);
                            assert!(clip.expand(0.5).contains_rect(rect), "{lang:?} {needle:?} cut: {rect:?} in {clip:?}");
                            assert!(rect.right() < DESIGN_WIDTH / 2.0 + 120.0, "{lang:?} {needle:?} runs into the next column: {rect:?}");
                        }
                        let buttons = texts.iter().filter(|(t, _, _)| t == dlss_strings(lang).install_now).count();
                        assert!(note != r.file_missing || buttons >= 1, "{lang:?}");

                        let (_, out) = render_for_test(&mut app, Tab::Play, system_fonts, size, 1.0);
                        let said = collect_text_rects(&out.shapes).iter().any(|(t, _, _)| t.contains("· Ray Reconstruction"));
                        assert_eq!(said, on && summary.is_some(), "{lang:?} {note}");
                        let line = app.upscaler_summary();
                        match &summary {
                            Some(s) if on => assert!(line.ends_with(s.as_str()), "{line}"),
                            _ => assert_eq!(line, format!("{upscaler} ({})", app.gfx.upscaler_mode)),
                        }
                    }
                }
            }
        }
    }

    /// The warning and its button stand on the Play page, beside the upscaler's choice and with the
    /// libraries, in every language, where something the card can use is missing, and nowhere else.
    #[test]
    fn missing_nvidia_files_are_said_where_the_upscaler_is_chosen() {
        let exe = std::env::current_exe().unwrap().to_string_lossy().into_owned();
        let rtx = |name: &str, [sr, rr, fg]: [bool; 3]| HardwareProbe {
            gpu_name: name.to_owned(),
            dlss_present: sr,
            dlss_rr_present: rr,
            dlss_fg_present: fg,
            ..nvidia_missing_dlls(16)
        };
        let amd = HardwareProbe {
            gpu_name: "AMD Radeon RX 7900 XTX".to_owned(),
            gpu_vendor: GpuVendor::Amd,
            nvidia_shader_heap_mb: None,
            ..nvidia_missing_dlls(24)
        };
        let (a4080, a3060) = ("NVIDIA GeForce RTX 4080", "NVIDIA GeForce RTX 3060 Ti");
        // Buttons on the Play page, beside the upscaler, with the libraries and with Ray Reconstruction.
        for (hw, files, buttons) in [
            (rtx(a4080, [false; 3]), "nvngx_dlss.dll nvngx_dlssd.dll nvngx_dlssg.dll", [1, 1, 2]),
            (rtx(a4080, [false, true, true]), "nvngx_dlss.dll", [1, 1, 1]),
            (rtx(a4080, [true, false, true]), "nvngx_dlssd.dll", [1, 0, 2]),
            (rtx(a4080, [true, true, false]), "nvngx_dlssg.dll", [1, 0, 1]),
            (rtx(a4080, [true; 3]), "", [0; 3]),
            (rtx(a3060, [false; 3]), "nvngx_dlss.dll nvngx_dlssd.dll", [1, 1, 2]),
            (rtx(a3060, [true, true, false]), "", [0; 3]),
            (amd, "", [0; 3]),
        ] {
            for system_fonts in [false, true] {
                for lang in UiLang::ALL {
                    let t = dlss_strings(lang);
                    let cfg = LauncherConfig { game_exe: exe.clone(), ..LauncherConfig::default() };
                    let mut app = LegendApp::for_layout_test(cfg, GraphicsSettings::default(), hw.clone(), lang);
                    let pages = [(Tab::Play, GfxView::Settings), (Tab::Graphics, GfxView::Settings), (Tab::Graphics, GfxView::Upscalers)];
                    for ((tab, view), want) in pages.into_iter().zip(buttons) {
                        app.gfx_view = view;
                        let size = Vec2::new(DESIGN_WIDTH, DESIGN_HEIGHT);
                        let (overflow, out) = render_for_test(&mut app, tab, system_fonts, size, 1.0);
                        let place = format!("{lang:?} {} {files:?} {tab:?}/{view:?}", hw.gpu_name);
                        assert!(overflow <= 0.5, "{place}: {overflow:.1} pt");
                        let texts = collect_text_rects(&out.shapes);
                        let found: Vec<_> = texts.iter().filter(|(text, _, _)| text == t.install_now).collect();
                        assert_eq!(found.len(), want, "{place}");
                        for (_, rect, clip) in found {
                            assert!(clip.expand(0.5).contains_rect(*rect), "{place}: {rect:?} in {clip:?}");
                        }
                        // The banner names what is missing, and nothing that is not.
                        if tab == Tab::Play {
                            let said = texts.iter().find(|(text, _, _)| text.starts_with(t.missing_for_card));
                            assert_eq!(said.is_some(), want > 0, "{place}");
                            for library in dlss_install::ALL {
                                let named = said.is_some_and(|(text, _, _)| text.contains(&format!("({})", library.name)));
                                assert_eq!(named, files.split(' ').any(|f| f == library.name), "{place} {}", library.name);
                            }
                        }
                    }
                }
            }
        }
    }

    fn set_dlss_step(app: &LegendApp, step: &InstallStep) {
        if let InstallStep::Fetching { nth, of, library } = *step {
            assert!(app.dlss_work.begin(library, of));
            app.dlss_work.fetching(nth, of, library);
        } else {
            app.dlss_work.run(|| step.clone());
        }
    }

    /// While NVIDIA's files are on their way the game is not started, and that is said. What came of
    /// the download is said in full: what is there, and what was left alone.
    #[test]
    fn the_game_waits_for_the_download_and_its_end_is_told_truly() {
        let exe = std::env::current_exe().unwrap().to_string_lossy().into_owned();
        let cfg = LauncherConfig { game_exe: exe, ..LauncherConfig::default() };
        for lang in UiLang::ALL {
            let t = dlss_strings(lang);
            let mut app = LegendApp::for_layout_test(cfg.clone(), GraphicsSettings::default(), nvidia_missing_dlls(16), lang);
            set_dlss_step(&app, &InstallStep::Fetching { nth: 1, of: 3, library: &dlss_install::SUPER_RESOLUTION });
            app.handle_launch_click(&egui::Context::default());
            assert!(app.pending_launch.lock().unwrap().is_none(), "{lang:?}");
            assert_eq!((app.status_line.as_str(), app.status_is_error), (t.wait, true));

            let (sr, rr) = (dlss_install::SUPER_RESOLUTION.name, dlss_install::RAY_RECONSTRUCTION.name);
            for (step, names, is_error) in [
                (InstallStep::Done { installed: vec![sr, rr], kept: vec![] }, vec![t.done], false),
                (InstallStep::Done { installed: vec![rr], kept: vec![sr] }, vec![t.done, sr], false),
                (InstallStep::Done { installed: vec![], kept: vec![sr] }, vec![sr], false),
                (InstallStep::Failed { installed: vec![], why: "offline".into() }, vec!["offline"], true),
                (InstallStep::Failed { installed: vec![sr, rr], why: "offline".into() }, vec![sr, rr, "offline"], true),
            ] {
                let (said, error) = app.dlss_outcome(&step).unwrap();
                assert!(names.iter().all(|name| said.contains(name)) && !said.contains('{'), "{lang:?} {said}");
                assert_eq!(error, is_error);
                // "Installed" only where something was, "not installed" only where nothing was.
                let some = matches!(&step, InstallStep::Done { installed, .. } if !installed.is_empty());
                assert_eq!(said.contains(t.done), some, "{lang:?} {said}");
                assert_eq!(said.contains(t.failed), matches!(&step, InstallStep::Failed { installed, .. } if installed.is_empty()));
            }
        }
    }

    /// The install popup lies whole on the page in every language, font and state, the download waits
    /// for the licence, and what comes after it is said.
    #[test]
    fn the_dlss_popup_fits_and_waits_for_the_licence() {
        let exe = std::env::current_exe().unwrap().to_string_lossy().into_owned();
        let (none, all) = (nvidia_missing_dlls(16), HardwareProbe {
            dlss_present: true,
            dlss_rr_present: true,
            dlss_fg_present: true,
            ..nvidia_missing_dlls(16)
        });
        let fetching = InstallStep::Fetching { nth: 2, of: 3, library: &dlss_install::RAY_RECONSTRUCTION };
        let why = "nvngx_dlss.dll: SHA-256 mismatch: expected ".to_owned() + &"0".repeat(64) + ", got " + &"f".repeat(64);
        let failed = InstallStep::Failed { installed: Vec::new(), why: why.clone() };
        let partly = InstallStep::Failed { installed: vec!["nvngx_dlss.dll", "nvngx_dlssd.dll"], why };
        let names = dlss_install::ALL.map(|library| library.name);
        let done = InstallStep::Done { installed: names.into(), kept: Vec::new() };
        let kept = InstallStep::Done { installed: names.into(), kept: names.into() };
        for system_fonts in [false, true] {
            for lang in UiLang::ALL {
                let t = dlss_strings(lang);
                for (hw, step, needles) in [
                    (&none, InstallStep::Idle, vec![t.accept, t.download, t.open_folder, t.check_again, t.missing]),
                    (&none, fetching.clone(), vec![t.accept, t.check_again, t.missing]),
                    (&none, failed.clone(), vec![t.accept, t.download, t.check_again]),
                    (&none, partly.clone(), vec![t.accept, t.download, t.check_again]),
                    (&all, done.clone(), vec![t.done, t.use_dlss, t.found, t.streamline]),
                    (&all, kept.clone(), vec![t.use_dlss, t.found, t.streamline]),
                    (&all, InstallStep::Idle, vec![t.all_there, t.use_dlss]),
                ] {
                    let cfg = LauncherConfig { game_exe: exe.clone(), ..LauncherConfig::default() };
                    let gfx = GraphicsSettings { upscaler: "fsr".to_owned(), ..GraphicsSettings::default() };
                    let mut app = LegendApp::for_layout_test(cfg, gfx, hw.clone(), lang);
                    app.dlss_popup = Some(DlssPopup { accepted: true });
                    set_dlss_step(&app, &step);
                    app.dlss_work.bytes.store(20 << 20, Ordering::Relaxed);
                    let size = Vec2::new(DESIGN_WIDTH, DESIGN_HEIGHT);
                    let (_, out) = render_for_test(&mut app, Tab::Play, system_fonts, size, 1.0);
                    let texts = collect_text_rects(&out.shapes);
                    let canvas = Rect::from_min_size(Pos2::ZERO, size).shrink(8.0);
                    for needle in needles.into_iter().chain([strings(lang).btn_close, t.title]) {
                        let (rect, clip) = texts.iter().rev().find(|(text, _, _)| text == needle).copied_or_clone(needle, lang);
                        assert!(clip.expand(0.5).contains_rect(rect) && canvas.contains_rect(rect), "{lang:?} {step:?} {needle:?}: {rect:?} in {clip:?}");
                    }
                    // What came of it is said, with the names where only some were installed or kept.
                    if let Some((said, _)) = app.dlss_outcome(&step) {
                        let (_, rect, clip) = texts.iter().rev().find(|(text, _, _)| *text == said).expect("what came of it");
                        assert!(clip.expand(0.5).contains_rect(*rect) && canvas.contains_rect(*rect), "{lang:?} {step:?}");
                    }
                    let download = texts.iter().any(|(text, _, _)| text == t.download);
                    assert_eq!(download, !dlss_install::missing(hw).is_empty() && step != fetching, "{lang:?} {step:?}");
                    let progress = texts.iter().any(|(text, _, _)| text == "20 MB / 46 MB");
                    assert_eq!(progress, step == fetching, "{lang:?}");
                }
            }
        }

        // Clicks: the download's button is dead until the licence is accepted, and closing forgets that.
        let cfg = LauncherConfig { game_exe: exe, ..LauncherConfig::default() };
        let mut app = LegendApp::for_layout_test(cfg, GraphicsSettings::default(), none, UiLang::En);
        let t = dlss_strings(UiLang::En);
        app.open_dlss_popup();
        let ctx = egui::Context::default();
        apply_workbench_style(&ctx);
        let picture = |app: &mut LegendApp, events: Vec<egui::Event>| {
            let screen_rect = Some(Rect::from_min_size(Pos2::ZERO, Vec2::new(DESIGN_WIDTH, DESIGN_HEIGHT)));
            let out = ctx.run(egui::RawInput { screen_rect, events, ..Default::default() }, |ctx| {
                app.draw_frame(ctx);
            });
            collect_text_rects(&out.shapes)
        };
        let click = |app: &mut LegendApp, needle: &str| {
            for _ in 0..3 {
                picture(app, Vec::new());
            }
            let texts = picture(app, Vec::new());
            let (rect, _) = texts.iter().rev().find(|(text, _, _)| text == needle).copied_or_clone(needle, UiLang::En);
            let pos = rect.center();
            let button = |pressed| egui::Event::PointerButton {
                pos,
                button: egui::PointerButton::Primary,
                pressed,
                modifiers: egui::Modifiers::default(),
            };
            picture(app, vec![egui::Event::PointerMoved(pos)]);
            picture(app, vec![button(true)]);
            picture(app, vec![button(false)]);
        };
        click(&mut app, t.download);
        assert_eq!(app.dlss_work.step(), InstallStep::Idle);
        assert!(!app.dlss_popup.unwrap().accepted);
        click(&mut app, t.accept);
        assert!(app.dlss_popup.unwrap().accepted);
        // Nor is it begun under an update of Legend, which would close the launcher; that is said.
        let stage = "Downloading & verifying v9.9.9...";
        *app.install_state.lock().unwrap() = InstallState::Working { stage: stage.to_owned(), bytes_total: 1 };
        click(&mut app, t.download);
        assert_eq!(app.dlss_work.step(), InstallStep::Idle);
        assert!(picture(&mut app, Vec::new()).iter().any(|(text, _, _)| text == stage));
        *app.install_state.lock().unwrap() = InstallState::Idle;
        click(&mut app, strings(UiLang::En).btn_close);
        assert!(app.dlss_popup.is_none());
        // The warning's own button opens it again, with the licence to be accepted anew.
        click(&mut app, t.install_now);
        assert!(!app.dlss_popup.unwrap().accepted);
    }

    /// A look at the system that finds the files writes the preset's DLSS into both files, also the
    /// one that follows a save made with an older look.
    #[test]
    fn a_preset_set_without_dlss_takes_it_when_the_files_are_found() {
        let root = std::env::temp_dir().join(format!("legend_preset_dlss_{}", std::process::id()));
        let cfg = LauncherConfig { data_dir: root.join("data").to_string_lossy().into_owned(), ..LauncherConfig::default() };
        let ini_path = cfg.resolved_settings_ini();
        std::fs::create_dir_all(ini_path.parent().unwrap()).unwrap();
        let mut app = LegendApp::for_layout_test(cfg, GraphicsSettings::default(), nvidia_missing_dlls(16), UiLang::De);
        app.cfg_path = root.join("legend-launcher.json");
        app.ini_path = ini_path.clone();
        app.cfg.active_preset = Some(HardwarePreset::AutoRecommended);
        apply_preset(HardwarePreset::AutoRecommended, &app.hw, &mut app.cfg, &mut app.gfx);
        let on_disk = |app: &LegendApp| {
            let cfg: LauncherConfig = serde_json::from_str(&std::fs::read_to_string(&app.cfg_path).unwrap()).unwrap();
            let ini = GraphicsSettings::from_ini(&SettingsIniFile::load_or_default(&ini_path).unwrap());
            (cfg.preset_waits_for_dlss, ini.upscaler)
        };
        assert!(app.write_settings());
        app.settle_preset();
        assert_eq!(on_disk(&app), (true, "fsr".to_owned()));
        app.hw.dlss_present = true;
        // Folders changed, and what is there not read yet.
        app.ini_path = root.join("settings.ini");
        app.settle_preset();
        assert_eq!(on_disk(&app), (true, "fsr".to_owned()));
        app.ini_path = ini_path.clone();
        app.settle_preset();
        assert_eq!(on_disk(&app), (false, "dlss".to_owned()));
        assert_eq!(app.cfg.active_preset, Some(HardwarePreset::AutoRecommended));
        std::fs::remove_dir_all(&root).unwrap();
    }

    /// An app with a preset that waits for DLSS, both files saved.
    fn waiting_for_dlss(tag: &str) -> (LegendApp, PathBuf) {
        let (mut app, root) = app_in(tag, nvidia_missing_dlls(16));
        app.cfg.active_preset = Some(HardwarePreset::AutoRecommended);
        apply_preset(HardwarePreset::AutoRecommended, &app.hw, &mut app.cfg, &mut app.gfx);
        assert!(app.write_settings());
        assert!(app.cfg.preset_waits_for_dlss);
        (app, root)
    }

    /// Whether the launcher's file says the preset waits for DLSS, and the game's settings.
    fn saved_cfg(app: &LegendApp) -> LauncherConfig {
        serde_json::from_slice(&std::fs::read(&app.cfg_path).unwrap()).unwrap()
    }

    fn saved(app: &LegendApp) -> (bool, GraphicsSettings) {
        let cfg = saved_cfg(app);
        let ini = SettingsIniFile::load_or_default(&app.ini_path).unwrap();
        (cfg.preset_waits_for_dlss, GraphicsSettings::from_ini(&ini))
    }

    /// The game's own menu writes `settings.ini`.
    fn game_menu_sets(app: &LegendApp, settings: &[(&str, &str)]) {
        let mut ini = SettingsIniFile::load_or_default(&app.ini_path).unwrap();
        for (key, value) in settings {
            ini.set(key, value, IniSection::Picture);
        }
        std::fs::write(&app.ini_path, ini.to_text()).unwrap();
    }

    /// What the game's own menu wrote while a preset waited for DLSS stays when the files come:
    /// only the upscaler and its sharpening are set, and the upscaler only where the menu left it
    /// as the preset had it. A save in the launcher later keeps it too.
    #[test]
    fn what_the_game_menu_wrote_stays_when_dlss_comes() {
        for (picked_in_game, upscaler) in [("fsr", "dlss"), ("off", "off")] {
            let (mut app, root) = waiting_for_dlss(&format!("menu_{picked_in_game}"));
            game_menu_sets(&app, &[("motion_blur", "on"), ("upscaler", picked_in_game)]);
            app.hw.dlss_present = true;
            app.settle_preset();
            let (waits, ini) = saved(&app);
            assert!(!waits && !app.cfg.preset_waits_for_dlss && !app.status_is_error, "{}", app.status_line);
            assert_eq!((ini.motion_blur.as_str(), ini.upscaler.as_str()), ("on", upscaler));

            game_menu_sets(&app, &[("texture_detail", "1 level down")]);
            app.gfx.hud_scale = "75%".to_owned();
            assert!(app.write_settings());
            let (_, ini) = saved(&app);
            let got = [&ini.motion_blur, &ini.upscaler, &ini.texture_detail, &ini.hud_scale];
            assert_eq!(got, ["on", upscaler, "1 level down", "75%"], "{picked_in_game}");
            assert_eq!(app.gfx.texture_detail, "1 level down", "the launcher shows what was saved");
            std::fs::remove_dir_all(&root).unwrap();
        }
    }

    /// When the files come only what changes is written: a sharpening the launcher does not offer,
    /// set by hand, is not taken for `default` and written over.
    #[test]
    fn a_sharpening_set_by_hand_stays_when_dlss_comes() {
        let (mut app, root) = waiting_for_dlss("sharpening_by_hand");
        game_menu_sets(&app, &[("upscaler_sharpening", "0.35")]);
        app.hw.dlss_present = true;
        app.settle_preset();
        let (waits, ini) = saved(&app);
        assert!(!waits && !app.status_is_error, "{}", app.status_line);
        assert_eq!(ini.upscaler, "dlss");
        let raw = SettingsIniFile::load_or_default(&app.ini_path).unwrap();
        assert_eq!(raw.get("upscaler_sharpening").as_deref(), Some("0.35"));
        std::fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn auto_reset_cannot_claim_a_preset_when_the_original_is_selected() {
        let (mut app, root) = app_in("reset_original", nvidia_missing_dlls(8));
        crate::settings_ini::select_small_card_profile(true, &app.hw, &mut app.cfg, &mut app.gfx);
        assert!(app.save_all());
        app.cfg.active_preset_revision = 0;
        app.status_line = "previous".to_owned();
        app.apply_selected_preset(HardwarePreset::AutoRecommended);
        assert_eq!(app.status_line, "previous");
        assert_eq!(app.cfg.active_preset_revision, 0);
        assert!(app.preset_unsaved.is_none());
        assert_eq!(app.cfg.console, ConsoleProfile::SeriesX);
        assert!(saved_cfg(&app).original_on_small_card);
        std::fs::remove_dir_all(&root).unwrap();
    }
    #[test]
    fn original_profile_and_f10_graphics_survive_two_saves() {
        let (mut app, root) = app_in("original_x", nvidia_missing_dlls(8));
        app.apply_selected_preset(HardwarePreset::AutoRecommended);
        crate::settings_ini::select_small_card_profile(true, &app.hw, &mut app.cfg, &mut app.gfx);
        assert!(app.save_all());
        game_menu_sets(&app, &[("resolution", "3840x2160"), ("upscaler_mode", "native")]);
        assert!(app.save_all());
        app.reload_ini_from_disk();
        assert!(app.save_all());
        let (cfg, gfx) = (saved_cfg(&app), saved(&app).1);
        assert_eq!(cfg.console, ConsoleProfile::SeriesX);
        assert!(cfg.original_on_small_card);
        assert_eq!(gfx.resolution, "3840x2160");
        assert_eq!(gfx.texture_detail, "full");
        assert_eq!(gfx.upscaler_mode, "native");
        std::fs::remove_dir_all(&root).unwrap();
    }
    #[test]
    fn a_series_s_player_can_keep_full_detail_and_native_without_changing_console() {
        let (mut app, root) = app_in("guard_merge", nvidia_missing_dlls(8));
        app.apply_selected_preset(HardwarePreset::Vram8GbSafeSeriesS);
        assert!(app.cfg.active_preset.is_some());
        assert!(app.save_all());
        game_menu_sets(&app, &[("texture_detail", "full"), ("upscaler_mode", "native"), ("upscaler_sharpening", "0.35")]);
        app.gfx.hud_scale = "75%".to_owned();
        assert!(app.save_all());
        let chosen = ["full", "native", "75%"];
        let cfg = saved_cfg(&app);
        assert_eq!(cfg.console, ConsoleProfile::SeriesS);
        assert_eq!(cfg.active_preset, None);
        assert!(!cfg.preset_waits_for_dlss);
        assert_eq!([app.gfx.texture_detail.as_str(), app.gfx.upscaler_mode.as_str(), app.gfx.hud_scale.as_str()], chosen);
        let (_, ini) = saved(&app);
        assert_eq!([ini.texture_detail.as_str(), ini.upscaler_mode.as_str(), ini.hud_scale.as_str()], chosen);
        let sharpening = |app: &LegendApp| SettingsIniFile::load_or_default(&app.ini_path).unwrap().get("upscaler_sharpening");
        assert_eq!(sharpening(&app).as_deref(), Some("0.35"));

        assert!(app.save_all());
        assert_eq!(sharpening(&app).as_deref(), Some("0.35"), "the save after it");
        app.reload_ini_from_disk();
        assert_eq!(app.gfx.upscaler_sharpening, "default", "shown as the launcher offers it");
        app.gfx.hud_scale = "100%".to_owned();
        assert!(app.save_all());
        assert_eq!(sharpening(&app).as_deref(), Some("0.35"), "a save after the file was read anew");
        let (_, ini) = saved(&app);
        assert_eq!([ini.texture_detail.as_str(), ini.upscaler_mode.as_str(), ini.hud_scale.as_str()], ["full", "native", "100%"]);

        app.gfx.upscaler_sharpening = "0.5".to_owned();
        assert!(app.save_all());
        assert_eq!(sharpening(&app).as_deref(), Some("0.5"), "picked here");
        app.apply_selected_preset(HardwarePreset::Vram8GbSafeSeriesS);
        let (cfg, gfx) = (saved_cfg(&app), saved(&app).1);
        assert_eq!(cfg.active_preset, Some(HardwarePreset::Vram8GbSafeSeriesS));
        assert_eq!(gfx.texture_detail, "1 level down");
        assert_eq!(gfx.upscaler_mode, "balanced");
        std::fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn menu_changes_on_disk_survive_an_old_preset_but_never_unlock_x_or_4k() {
        for gb in [6, 8] {
            let (mut app, root) = app_in("saved_menu", nvidia_missing_dlls(gb));
            app.apply_selected_preset(HardwarePreset::AutoRecommended);
            game_menu_sets(&app, &[("texture_detail", "full"), ("upscaler_mode", "native")]);
            app.reload_ini_from_disk();
            app.cfg.active_preset_revision = 0;
            app.first_look(Startup { cfg_existed: true, ini_existed: true });
            let (cfg, gfx) = (saved_cfg(&app), saved(&app).1);
            assert_eq!(cfg.active_preset, None);
            assert_eq!(cfg.console, ConsoleProfile::SeriesS);
            assert_eq!((gfx.texture_detail.as_str(), gfx.upscaler_mode.as_str()), ("full", "native"));
            app.cfg.console = ConsoleProfile::SeriesX;
            game_menu_sets(&app, &[("resolution", "3840x2160")]);
            assert!(app.save_all());
            let (cfg, gfx) = (saved_cfg(&app), saved(&app).1);
            assert_eq!(cfg.console, ConsoleProfile::SeriesS);
            assert_eq!(gfx.resolution, "1920x1080");
            assert_eq!(gfx.texture_detail, "1 level down");
            assert_eq!(gfx.upscaler_mode, "balanced");
            std::fs::remove_dir_all(&root).unwrap();
        }
    }

    /// A preset sets its keys at the save after it also where it sets them to `default` over a value
    /// the launcher does not offer (which reads as `default` too); a key it does not set stays as
    /// the file has it, also such a value.
    #[test]
    fn a_preset_sets_its_keys_over_values_the_launcher_does_not_offer() {
        let (mut app, root) = app_in("preset_by_hand", nvidia_missing_dlls(16));
        assert!(app.save_all());
        game_menu_sets(&app, &[("frame_generator", "xefg"), ("upscaler_sharpening", "0.35"), ("hud_scale", "110%")]);
        app.reload_ini_from_disk();
        assert_eq!((app.gfx.frame_generator.as_str(), app.gfx.hud_scale.as_str()), ("default", "default"));
        app.apply_selected_preset(HardwarePreset::LowLatency);
        assert!(!app.status_is_error, "{}", app.status_line);
        let raw = SettingsIniFile::load_or_default(&app.ini_path).unwrap();
        let got = |key: &str| raw.get(key).unwrap_or_default();
        assert_eq!(got("frame_generator"), "default");
        assert_eq!(got("upscaler_sharpening"), app.gfx.upscaler_sharpening);
        assert_eq!(got("hud_scale"), "110%");
        std::fs::remove_dir_all(&root).unwrap();
    }

    /// Where `settings.ini` cannot be written, the preset keeps waiting for DLSS and the status
    /// says why; once it can, the next look ends the wait. The same for the launcher's own file.
    #[cfg(windows)]
    #[test]
    fn a_preset_waits_for_dlss_until_both_files_are_saved() {
        use std::os::windows::fs::OpenOptionsExt;
        const FILE_SHARE_READ: u32 = 1;
        // Others may read the file, but not replace it.
        let hold = |path: &Path| {
            std::fs::OpenOptions::new().read(true).share_mode(FILE_SHARE_READ).open(path).unwrap()
        };
        let (mut app, root) = waiting_for_dlss("dlss_blocked");
        app.hw.dlss_present = true;

        let held = hold(&app.ini_path);
        app.settle_preset();
        assert!(app.status_is_error && app.status_line.contains("settings.ini"), "{}", app.status_line);
        assert!(app.cfg.preset_waits_for_dlss);
        let (waits, ini) = saved(&app);
        assert!(waits);
        assert_eq!(ini.upscaler, "fsr");
        drop(held);

        let held = hold(&app.cfg_path);
        app.settle_preset();
        assert!(app.status_is_error && app.status_line.contains("launcher config"), "{}", app.status_line);
        assert!(app.cfg.preset_waits_for_dlss);
        let (waits, ini) = saved(&app);
        assert!(waits);
        assert_eq!(ini.upscaler, "dlss");
        drop(held);

        app.set_status("", false);
        app.settle_preset();
        assert!(!app.status_is_error, "{}", app.status_line);
        assert!(!app.cfg.preset_waits_for_dlss);
        let (waits, ini) = saved(&app);
        assert!(!waits);
        assert_eq!((ini.upscaler.as_str(), app.gfx.upscaler.as_str()), ("dlss", "dlss"));
        std::fs::remove_dir_all(&root).unwrap();
    }

    /// An app with the game chosen whose two files lie in a folder of its own.
    fn app_in(tag: &str, hw: HardwareProbe) -> (LegendApp, PathBuf) {
        let root = std::env::temp_dir().join(format!("legend_probe_{tag}_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let cfg = LauncherConfig {
            game_exe: std::env::current_exe().unwrap().to_string_lossy().into_owned(),
            data_dir: root.join("data").to_string_lossy().into_owned(),
            ..LauncherConfig::default()
        };
        let ini_path = cfg.resolved_settings_ini();
        std::fs::create_dir_all(ini_path.parent().unwrap()).unwrap();
        let mut app = LegendApp::for_layout_test(cfg, GraphicsSettings::default(), hw, UiLang::En);
        app.cfg_path = root.join("legend-launcher.json");
        app.ini_path = ini_path;
        (app, root)
    }

    #[test]
    fn the_play_page_never_offers_x_on_a_series_s_card() {
        for lang in UiLang::ALL {
            for gb in [6, 8] {
                let hw = nvidia_missing_dlls(gb);
                let mut cfg = LauncherConfig::default();
                let mut gfx = GraphicsSettings::default();
                apply_preset(default_preset_for_hardware(&hw), &hw, &mut cfg, &mut gfx);
                let mut app = LegendApp::for_layout_test(cfg, gfx, hw, lang);
                let (_, out) = render_for_test(&mut app, Tab::Play, false, Vec2::new(DESIGN_WIDTH, DESIGN_HEIGHT), 1.0);
                let texts = collect_text_rects(&out.shapes);
                assert!(texts.iter().any(|(t, _, _)| t == "Legend Balanced"));
                assert!(texts.iter().any(|(t, _, _)| t == "Legend Performance"));
                assert!(!texts.iter().any(|(t, _, _)| t == "Legend Quality"));
                for preset in [HardwarePreset::AutoRecommended, HardwarePreset::Performance] {
                    let label = format!("Series S · {}", preset_subtitle(preset, lang));
                    assert_eq!(texts.iter().filter(|(t, _, _)| *t == label).count(), 1, "{label}");
                }
                let labels = strings(lang);
                let buttons = texts.iter().filter(|(t, _, _)| t == labels.btn_apply || t == labels.badge_active);
                assert_eq!(buttons.count(), 2);
                assert_eq!(texts.iter().filter(|(t, _, _)| t == labels.badge_active).count(), 1);
            }
        }
    }

    #[test]
    fn small_adapters_offer_only_series_s_and_ignore_unavailable_presets() {
        for (gb, mode, limit) in [(6, "performance", 512), (8, "balanced", 1024)] {
            let (mut app, root) = app_in("series_s_only", nvidia_missing_dlls(gb));
            app.first_look(Startup { cfg_existed: false, ini_existed: false });
            assert_eq!(app.cfg.console, ConsoleProfile::SeriesS);
            assert_eq!(app.gfx.upscaler_mode, mode);
            assert_eq!(app.cfg.max_texture_dim.effective_dim(app.hw.vram_gib()), limit);
            assert_eq!(app.cfg.active_preset.unwrap().title_for(&app.hw), "Legend Balanced");
            for preset in HardwarePreset::ALL {
                if preset.available(&app.hw) {
                    app.apply_selected_preset(preset);
                    assert_eq!(app.cfg.console, ConsoleProfile::SeriesS);
                    assert_eq!(app.cfg.active_preset, Some(preset));
                    assert!(!preset.title_for(&app.hw).contains("Series X"));
                    assert!(app.cfg.max_texture_dim.effective_dim(app.hw.vram_gib()) <= limit);
                } else {
                    let before = (app.cfg.clone(), std::fs::read(&app.ini_path).unwrap());
                    app.apply_selected_preset(preset);
                    assert_eq!(before, (app.cfg.clone(), std::fs::read(&app.ini_path).unwrap()));
                }
            }
            assert!(!HardwarePreset::HighQualitySeriesX1440p.available(&app.hw));
            std::fs::remove_dir_all(&root).unwrap();
        }
    }

    #[test]
    fn saved_pro_does_not_replace_personal_settings_after_an_adapter_change() {
        let (mut app, root) = app_in("series_s_migrate", nvidia_missing_dlls(8));
        app.cfg.active_preset = Some(HardwarePreset::HighQualitySeriesX1440p);
        app.cfg.active_preset_revision = 0;
        app.cfg.console = ConsoleProfile::SeriesX;
        app.cfg.preset_waits_for_dlss = true;
        app.gfx.upscaler_mode = "quality".to_owned();
        app.gfx.hud_scale = "75%".to_owned();
        app.first_look(Startup { cfg_existed: true, ini_existed: true });
        let saved: LauncherConfig = serde_json::from_slice(&std::fs::read(&app.cfg_path).unwrap()).unwrap();
        assert_eq!(saved.active_preset, None);
        assert_eq!(saved.console, ConsoleProfile::SeriesS);
        assert!(!saved.preset_waits_for_dlss);
        assert_eq!(app.gfx.upscaler_mode, "quality");
        assert_eq!(app.gfx.hud_scale, "75%");
        std::fs::remove_dir_all(&root).unwrap();
    }

    /// A hardware check that finds `hw`.
    fn finds(hw: &HardwareProbe) -> impl FnOnce() -> ProbeResult + Send + use<> {
        let hw = hw.clone();
        move || ProbeResult { adapter: AdapterProbe::of(&hw), hw, opti: OptiScan::default() }
    }

    /// Takes the hardware check's result once it is there, as each frame does.
    fn wait_for_probe(app: &mut LegendApp) {
        let until = std::time::Instant::now() + std::time::Duration::from_secs(20);
        while app.probe_pending() {
            assert!(std::time::Instant::now() < until, "the hardware check never came back");
            std::thread::sleep(std::time::Duration::from_millis(2));
            app.poll_background_results();
        }
    }

    /// Waits until a check that is no longer the newest has left its result.
    fn wait_for_slot(app: &LegendApp) {
        let until = std::time::Instant::now() + std::time::Duration::from_secs(20);
        while app.probe_slot.lock().unwrap().is_none() {
            assert!(std::time::Instant::now() < until, "the older check never ended");
            std::thread::sleep(std::time::Duration::from_millis(2));
        }
    }

    /// Before the hardware check is back the card is a stand-in with no warning and no Windows
    /// build: nothing may start the game or act on it, and every way there says why.
    #[test]
    fn nothing_acts_on_the_card_before_the_hardware_check_is_back() {
        let hw = nvidia_missing_dlls(16);
        let (mut app, root) = app_in("pending", hw.clone());
        assert!(app.can_launch());
        let ctx = egui::Context::default();
        let (go, wait) = std::sync::mpsc::channel::<()>();
        let check = finds(&hw);
        app.start_probe_with(&ctx, move || {
            let _ = wait.recv();
            check()
        });
        // As `new` leaves it until the first check is back: no card to read the files for.
        app.hw = HardwareProbe::default();
        app.adapter = None;
        assert!(app.probe_pending() && !app.can_launch());
        app.handle_launch_click(&ctx);
        assert!(app.pending_launch.lock().unwrap().is_none());
        app.apply_selected_preset(HardwarePreset::MaxFps);
        assert_eq!(app.cfg.active_preset, None);
        app.open_dlss_popup();
        assert!(app.dlss_popup.is_none());
        assert!(!app.apply_nv_heap_fix_now());
        // A save on the way does not let the Stability Guard judge the stand-in.
        app.gfx.reflex = "on".to_owned();
        assert!(app.save_all());
        assert_eq!(app.gfx.reflex, "on");

        go.send(()).unwrap();
        wait_for_probe(&mut app);
        assert_eq!((app.probe, app.hw.gpu_name.as_str()), (ProbeState::Ready, "NVIDIA GeForce RTX 4080"));
        assert!(app.can_launch());
        std::fs::remove_dir_all(&root).unwrap();
    }

    /// The preset's update and the Stability Guard's repairs the start waited for are done with the
    /// first result, and a rescan does not do them again.
    #[test]
    fn the_first_hardware_check_does_what_the_start_waited_for_once() {
        let amd = HardwareProbe {
            gpu_name: "AMD Radeon RX 7900 XTX".to_owned(),
            gpu_vendor: GpuVendor::Amd,
            nvidia_shader_heap_mb: None,
            ..nvidia_missing_dlls(24)
        };
        let (mut app, root) = app_in("first", HardwareProbe::default());
        app.cfg.active_preset = Some(HardwarePreset::LowLatency);
        app.cfg.active_preset_revision = 0;
        app.gfx.reflex = "on".to_owned();
        // As `new` leaves it.
        app.adapter = None;
        app.startup = Some(Startup { cfg_existed: true, ini_existed: true });
        let ctx = egui::Context::default();
        app.start_probe_with(&ctx, finds(&amd));
        wait_for_probe(&mut app);
        assert_eq!(app.probe, ProbeState::Ready);
        assert_eq!(app.cfg.active_preset_revision, CURRENT_PRESET_REVISION);
        assert_eq!(app.gfx.reflex, "default", "NVIDIA Reflex is reset on the Radeon");
        let saved: LauncherConfig = serde_json::from_str(&std::fs::read_to_string(&app.cfg_path).unwrap()).unwrap();
        assert_eq!(saved.active_preset_revision, CURRENT_PRESET_REVISION);

        // What only the first does is seen to be left alone by the second.
        app.cfg.active_preset_revision = 0;
        app.gfx.reflex = "on".to_owned();
        app.start_probe_with(&ctx, finds(&amd));
        wait_for_probe(&mut app);
        assert_eq!((app.cfg.active_preset_revision, app.gfx.reflex.as_str()), (0, "on"));
        std::fs::remove_dir_all(&root).unwrap();
    }

    /// A check that ends without a result, or finds a card that fails it, does not use up what the
    /// start waits for: the first check that passes does it (a first preset on a fresh install, the
    /// old profile's update and repairs), and a rescan after it does not. A settings.ini saved
    /// while the start waits gets no first preset over it.
    #[test]
    fn the_start_waits_for_the_first_hardware_check_that_passes() {
        let amd = HardwareProbe {
            gpu_name: "AMD Radeon RX 7900 XTX".to_owned(),
            gpu_vendor: GpuVendor::Amd,
            nvidia_shader_heap_mb: None,
            ..nvidia_missing_dlls(24)
        };
        let failing = HardwareProbe { gpu_warning: Some("no D3D12 device".to_owned()), ..amd.clone() };
        let ctx = egui::Context::default();
        let now = |app: &LegendApp| (app.cfg.active_preset, app.cfg.active_preset_revision, app.gfx.reflex.clone());
        for (case, old_profile, saved_meanwhile) in [("fresh", false, false), ("saved", false, true), ("old", true, false)] {
            let (mut app, root) = app_in(&format!("start_waits_{case}"), HardwareProbe::default());
            // As `new` leaves it.
            app.adapter = None;
            app.startup = Some(Startup { cfg_existed: old_profile, ini_existed: old_profile });
            if old_profile {
                app.cfg.active_preset = Some(HardwarePreset::LowLatency);
                app.cfg.active_preset_revision = 0;
                app.gfx.reflex = "on".to_owned();
            }
            let before = now(&app);

            app.start_probe_with(&ctx, || panic!("the driver went away"));
            wait_for_probe(&mut app);
            assert_eq!(app.probe, ProbeState::Failed, "{case}");
            app.start_probe_with(&ctx, finds(&failing));
            wait_for_probe(&mut app);
            assert_eq!(app.probe, ProbeState::Ready, "{case}");
            assert!(app.startup.is_some(), "{case}: the start still waits");
            assert_eq!(now(&app), before, "{case}: nothing done for it yet");
            assert!(!app.ini_path.is_file(), "{case}: no first preset written");
            if saved_meanwhile {
                app.gfx.motion_blur = "on".to_owned();
                assert!(app.save_all());
            }

            app.start_probe_with(&ctx, finds(&amd));
            wait_for_probe(&mut app);
            assert!(app.startup.is_none(), "{case}");
            let ini = GraphicsSettings::from_ini(&SettingsIniFile::load_or_default(&app.ini_path).unwrap());
            match case {
                "fresh" => assert_eq!(app.cfg.active_preset, Some(HardwarePreset::HighQualitySeriesX1440p)),
                "saved" => {
                    assert_eq!(app.cfg.active_preset, None);
                    assert_eq!(ini.motion_blur, "on");
                }
                _ => assert_eq!(now(&app), (Some(HardwarePreset::LowLatency), CURRENT_PRESET_REVISION, "default".to_owned())),
            }
            assert!(app.ini_path.is_file(), "{case}");

            // A rescan does none of it again.
            std::fs::remove_file(&app.ini_path).unwrap();
            app.cfg.active_preset = before.0;
            app.cfg.active_preset_revision = before.1;
            app.gfx.reflex = "on".to_owned();
            app.start_probe_with(&ctx, finds(&amd));
            wait_for_probe(&mut app);
            assert_eq!(now(&app), (before.0, before.1, "on".to_owned()), "{case}");
            assert!(!app.ini_path.is_file(), "{case}");
            std::fs::remove_dir_all(&root).unwrap();
        }
    }

    /// On a first start, where the folders move while the first check runs (as picking the game
    /// does) to a place with a settings.ini, the check's return writes no first preset over it.
    #[test]
    fn a_settings_ini_found_while_the_first_check_runs_gets_no_first_preset() {
        let hw = nvidia_missing_dlls(16);
        let (mut app, root) = app_in("first_preset_moved", hw.clone());
        // As `new` leaves it where neither file was there.
        app.adapter = None;
        app.startup = Some(Startup { cfg_existed: false, ini_existed: false });
        let ctx = egui::Context::default();
        let (go, wait) = std::sync::mpsc::channel::<()>();
        let check = finds(&hw);
        app.start_probe_with(&ctx, move || {
            let _ = wait.recv();
            check()
        });
        app.cfg.data_dir = root.join("picked").to_string_lossy().into_owned();
        let theirs = app.cfg.resolved_settings_ini();
        std::fs::create_dir_all(theirs.parent().unwrap()).unwrap();
        std::fs::write(&theirs, "[picture]\nmotion_blur = on\nupscaler_mode = ultra performance\n").unwrap();
        app.reload_ini_from_disk();
        assert_eq!(app.ini_path, theirs);
        go.send(()).unwrap();
        wait_for_probe(&mut app);
        assert_eq!((app.probe, app.cfg.active_preset), (ProbeState::Ready, None));
        let ini = GraphicsSettings::from_ini(&SettingsIniFile::load_or_default(&theirs).unwrap());
        assert_eq!((ini.motion_blur.as_str(), ini.upscaler_mode.as_str()), ("on", "ultra performance"));
        std::fs::remove_dir_all(&root).unwrap();
    }

    /// Only the newest check counts: an older one that ends later, or sooner, changes nothing.
    #[test]
    fn only_the_newest_hardware_check_counts() {
        let old = HardwareProbe { gpu_name: "NVIDIA GeForce RTX 3060 Ti".to_owned(), ..nvidia_missing_dlls(8) };
        let new = nvidia_missing_dlls(16);
        let (mut app, root) = app_in("newest", new.clone());
        let ctx = egui::Context::default();
        let blocked = |hw: &HardwareProbe| {
            let (go, wait) = std::sync::mpsc::channel::<()>();
            let check = finds(hw);
            (go, move || {
                let _ = wait.recv();
                check()
            })
        };

        // The older one ends last.
        let (go, late) = blocked(&old);
        app.start_probe_with(&ctx, late);
        app.start_probe_with(&ctx, finds(&new));
        wait_for_probe(&mut app);
        go.send(()).unwrap();
        wait_for_slot(&app);
        app.poll_background_results();
        assert_eq!((app.probe, app.hw.gpu_name.as_str()), (ProbeState::Ready, "NVIDIA GeForce RTX 4080"));

        // The older one ends first.
        app.start_probe_with(&ctx, finds(&old));
        let (go, late) = blocked(&new);
        app.start_probe_with(&ctx, late);
        wait_for_slot(&app);
        app.poll_background_results();
        assert!(app.probe_pending());
        go.send(()).unwrap();
        wait_for_probe(&mut app);
        assert_eq!(app.hw.gpu_name, "NVIDIA GeForce RTX 4080");

        // Nor does a result left late push out a newer one not taken yet.
        let slot = ProbeSlot::default();
        deliver_probe(&slot, 2, Err("newer".to_owned()));
        deliver_probe(&slot, 1, Err("older".to_owned()));
        assert!(matches!(slot.lock().unwrap().as_ref(), Some((2, Err(why))) if why == "newer"));
        std::fs::remove_dir_all(&root).unwrap();
    }

    /// A rescan that read the files before a newer look at them leaves only what it found of the
    /// cards: DLSS that a download brought while it ran stays found.
    #[test]
    fn an_older_rescan_does_not_undo_a_newer_look_at_the_files() {
        let hw = nvidia_missing_dlls(16);
        let (mut app, root) = app_in("stale_rescan", hw.clone());
        let dlss = root.join("dlss");
        std::fs::create_dir_all(&dlss).unwrap();
        app.cfg.dlss_path = dlss.to_string_lossy().into_owned();
        let ctx = egui::Context::default();
        let (go, wait) = std::sync::mpsc::channel::<()>();
        let check = finds(&hw);
        app.start_probe_with(&ctx, move || {
            let _ = wait.recv();
            check()
        });
        std::fs::write(dlss.join("nvngx_dlss.dll"), b"MZ").unwrap();
        // As the download's end does.
        app.refresh_probe();
        assert!(app.hw.dlss_present);
        go.send(()).unwrap();
        wait_for_probe(&mut app);
        assert_eq!(app.probe, ProbeState::Ready);
        assert!(app.hw.dlss_present, "the rescan's older look at the files counted");
        std::fs::remove_dir_all(&root).unwrap();
    }

    /// A check that ends without a result is no stand-in that lets the game start: it is said, and
    /// a rescan that works makes all well again.
    #[test]
    fn a_hardware_check_that_panics_is_a_failed_one() {
        let hw = nvidia_missing_dlls(16);
        let (mut app, root) = app_in("panic", hw.clone());
        let ctx = egui::Context::default();
        app.start_probe_with(&ctx, || panic!("the driver went away"));
        wait_for_probe(&mut app);
        assert_eq!(app.probe, ProbeState::Failed);
        assert!(!app.can_launch());
        let s = strings(UiLang::En);
        let warning = app.hw.gpu_warning.clone().unwrap_or_default();
        assert!(warning.starts_with(s.probe_failed) && warning.contains("the driver went away"), "{warning}");
        assert_eq!((app.status_line.as_str(), app.status_is_error), (s.probe_failed, true));
        app.handle_launch_click(&ctx);
        assert!(app.pending_launch.lock().unwrap().is_none());

        app.start_probe_with(&ctx, finds(&hw));
        wait_for_probe(&mut app);
        assert_eq!(app.probe, ProbeState::Ready);
        assert!(app.can_launch());
        std::fs::remove_dir_all(&root).unwrap();
    }

    /// Of a check that ended without a result nothing is run again on the UI thread, where the same
    /// panic would close the launcher: not when it is taken, not on a save, not while a rescan runs.
    #[test]
    fn a_failed_hardware_check_reads_nothing_on_the_ui_thread() {
        let hw = nvidia_missing_dlls(16);
        let (mut app, root) = app_in("panic_ui", hw.clone());
        let ctx = egui::Context::default();
        app.start_probe_with(&ctx, || panic!("reading the files went wrong"));
        wait_for_probe(&mut app);
        assert_eq!(app.probe, ProbeState::Failed);
        assert!(app.adapter.is_none());
        // No Windows build, memory or monitor: nothing was read.
        assert_eq!((app.hw.os_build, app.hw.ram_bytes, app.hw.monitor_width), (0, 0, 0));
        let failed = format!("{:?}", app.hw);
        assert!(app.save_all());
        assert_eq!(format!("{:?}", app.hw), failed);

        let (go, wait) = std::sync::mpsc::channel::<()>();
        let check = finds(&hw);
        app.start_probe_with(&ctx, move || {
            let _ = wait.recv();
            check()
        });
        app.refresh_probe();
        assert_eq!(format!("{:?}", app.hw), failed);
        assert!(!app.can_launch());
        go.send(()).unwrap();
        wait_for_probe(&mut app);
        assert!(app.can_launch());
        std::fs::remove_dir_all(&root).unwrap();
    }

    /// While the check runs, every page fits in every language with both fonts, and the status bar
    /// says what is going on.
    #[test]
    fn every_tab_fits_and_says_so_while_the_hardware_check_runs() {
        let exe = std::env::current_exe().unwrap().to_string_lossy().into_owned();
        let size = Vec2::new(DESIGN_WIDTH, DESIGN_HEIGHT);
        for system_fonts in [false, true] {
            for lang in UiLang::ALL {
                for game_exe in [String::new(), exe.clone()] {
                    let tabs: &[Tab] = if game_exe.is_empty() { &[Tab::Play] } else { &Tab::ALL };
                    let cfg = LauncherConfig { game_exe, ..LauncherConfig::default() };
                    let mut app = LegendApp::for_layout_test(cfg, GraphicsSettings::default(), HardwareProbe::default(), lang);
                    app.probe = ProbeState::Pending { number: 1 };
                    app.adapter = None;
                    assert!(!app.can_launch());
                    for &tab in tabs {
                        for view in [GfxView::Settings, GfxView::Upscalers] {
                            app.gfx_view = view;
                            let (overflow, out) = render_for_test(&mut app, tab, system_fonts, size, 1.0);
                            let place = format!("{lang:?} fonts {system_fonts} {tab:?}/{view:?}");
                            assert!(overflow <= 0.5, "{place}: {overflow:.1} pt");
                            let said = collect_text_rects(&out.shapes)
                                .iter()
                                .any(|(text, _, _)| text == strings(lang).probe_checking);
                            assert!(said, "{place}");
                        }
                    }
                }
            }
        }
    }

    trait FindTextExt {
        fn copied_or_clone(self, needle: &str, lang: UiLang) -> (Rect, Rect);
    }

    impl FindTextExt for Option<&(String, Rect, Rect)> {
        fn copied_or_clone(self, needle: &str, lang: UiLang) -> (Rect, Rect) {
            self.map(|(_, r, c)| (*r, *c))
                .unwrap_or_else(|| panic!("{lang:?}: label {needle:?} not rendered"))
        }
    }

    #[test]
    fn preset_import_clears_and_persists_active_preset_without_rewriting_ini() {
        let nanos = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let root = std::env::temp_dir().join(format!(
            "legend_r1_preset_import_{}_{}",
            std::process::id(),
            nanos
        ));
        let data_dir = root.join("data");
        std::fs::create_dir_all(&data_dir).unwrap();

        let cfg_path = root.join("legend-launcher.json");
        let cfg = LauncherConfig {
            data_dir: data_dir.to_string_lossy().into_owned(),
            active_preset: Some(HardwarePreset::LowLatency),
            ..LauncherConfig::default()
        };
        cfg.save(&cfg_path).unwrap();

        let settings_path = cfg.resolved_settings_ini();
        let controls_path = cfg.resolved_controls_ini();
        std::fs::create_dir_all(settings_path.parent().unwrap()).unwrap();
        std::fs::write(&settings_path, "[settings]\nupscaler = dlss\nmotion_blur = on\n").unwrap();
        std::fs::write(&controls_path, "[controls]\nprofile = modern\n").unwrap();

        let import_path = root.join("larp-settings-export.ini");
        std::fs::write(
            &import_path,
            "[larp-settings]\nformat = larp-settings\nversion = 1\n\n[settings]\nupscaler = default\nmotion_blur = off\n",
        )
        .unwrap();

        let hw = nvidia_missing_dlls(16);
        let mut app = LegendApp::for_layout_test(cfg, GraphicsSettings::default(), hw, UiLang::De);
        app.cfg_path = cfg_path.clone();
        app.ini_path = settings_path.clone();
        app.dirty_settings = false;

        app.share_preset_at(&import_path, true);

        assert_eq!(app.cfg.active_preset, None);
        assert!(!app.dirty_settings);
        assert!(!app.status_is_error, "status: {}", app.status_line);
        assert_eq!(app.gfx.upscaler, "default");
        assert_eq!(app.gfx.motion_blur, "off");

        // Close without clicking Save, then reload from disk: active_preset must stay None
        // and the imported settings.ini must remain intact.
        let reloaded: LauncherConfig =
            serde_json::from_str(&std::fs::read_to_string(&cfg_path).unwrap()).unwrap();
        assert_eq!(reloaded.active_preset, None);

        let ini_after = std::fs::read_to_string(&settings_path).unwrap();
        assert!(ini_after.contains("upscaler = default"), "ini:\n{ini_after}");
        assert!(ini_after.contains("motion_blur = off"), "ini:\n{ini_after}");

        let _ = std::fs::remove_dir_all(&root);
    }

    /// An import while a preset waits for DLSS, whose files came meanwhile: the import's look at
    /// the system finds them, and the imported upscaler stays, also where it is the one the preset
    /// sets without DLSS (FSR, where its files are there), which the end of the wait would take
    /// for the preset's own and set DLSS over. The preset and its wait end, in the launcher's file
    /// too. An import that fails or applies nothing leaves both as they were.
    #[test]
    fn an_import_ends_a_preset_that_waits_for_dlss_before_the_files_are_looked_at() {
        let (mut app, root) = waiting_for_dlss("import_fsr");
        // No game picked: the test's game folder is where the launcher's controls.ini lies, and an
        // import writes nothing there.
        app.cfg.game_exe.clear();
        let dlss = root.join("dlss");
        std::fs::create_dir_all(&dlss).unwrap();
        std::fs::write(dlss.join("nvngx_dlss.dll"), b"MZ").unwrap();
        app.cfg.dlss_path = dlss.to_string_lossy().into_owned();
        assert!(!app.hw.dlss_present, "no look at the system found them yet");
        // What the import's look at the system finds; the preset's upscaler without DLSS there.
        let found = inspect_system(app.adapter.as_ref().unwrap(), &app.cfg, &app.gfx.pipeline_cache_dir);
        assert!(found.dlss_present);
        let (mut cfg, mut without) = (app.cfg.clone(), GraphicsSettings::default());
        apply_preset(HardwarePreset::AutoRecommended, &HardwareProbe { dlss_present: false, ..found }, &mut cfg, &mut without);
        let imported = without.upscaler;
        let still_waits = |app: &LegendApp| {
            let (waits, _) = saved(app);
            (app.cfg.active_preset, app.cfg.preset_waits_for_dlss, waits)
        };
        let waiting = (Some(HardwarePreset::AutoRecommended), true, true);

        let import = root.join("import.ini");
        app.share_preset_at(&import, true);
        assert!(app.status_is_error, "{}", app.status_line);
        assert_eq!(still_waits(&app), waiting, "a failed import");
        std::fs::write(&import, "[larp-settings]\nformat = larp-settings\nversion = 1\n\n[settings]\n").unwrap();
        app.share_preset_at(&import, true);
        assert_eq!(still_waits(&app), waiting, "an import that applies nothing");

        std::fs::write(
            &import,
            format!("[larp-settings]\nformat = larp-settings\nversion = 1\n\n[settings]\nupscaler = {imported}\nmotion_blur = on\n"),
        )
        .unwrap();
        app.share_preset_at(&import, true);
        assert!(!app.status_is_error, "{}", app.status_line);
        assert!(app.hw.dlss_present, "the import's look at the system found the files");
        assert_eq!(still_waits(&app), (None, false, false));
        let saved_cfg: LauncherConfig = serde_json::from_str(&std::fs::read_to_string(&app.cfg_path).unwrap()).unwrap();
        assert_eq!(saved_cfg.active_preset, None);
        let (_, ini) = saved(&app);
        assert_eq!((ini.upscaler.as_str(), ini.motion_blur.as_str()), (imported.as_str(), "on"));
        assert_eq!(app.gfx.upscaler, imported);
        // Nor does a later look.
        app.refresh_probe();
        assert_eq!(saved(&app).1.upscaler, imported);
        std::fs::remove_dir_all(&root).unwrap();
    }

    #[test]
    fn play_tab_with_native_4k_ultra_pool_warning_never_overflows() {
        let current_exe = std::env::current_exe()
            .map(|p| p.to_string_lossy().into_owned())
            .unwrap_or_default();
        let hw = HardwareProbe {
            gpu_name: "NVIDIA GeForce RTX 4070".to_owned(),
            dlss_present: true,
            dlss_fg_present: true,
            streamline_present: true,
            hags: Some(true),
            monitor_width: 3840,
            monitor_height: 2160,
            ..nvidia_missing_dlls(12)
        };
        let ini = SettingsIniFile::parse(
            "[picture]\nresolution = 3840x2160\nupscaler = dlss\nupscaler_mode = native\n\
             [untested]\nlocal_shadow_quality = ultra\nglobal_illumination_quality = ultra\n",
        );
        let gfx = GraphicsSettings::from_ini(&ini);
        assert!(native_4k_ultra_pool_warning(&gfx, &ini, LauncherConfig::default().console, hw.vram_bytes));

        for lang in UiLang::ALL {
            let cfg = LauncherConfig {
                game_exe: current_exe.clone(),
                active_preset: Some(HardwarePreset::HighQualitySeriesX1440p),
                active_preset_revision: CURRENT_PRESET_REVISION,
                ..LauncherConfig::default()
            };
            let mut app = LegendApp::for_layout_test(cfg, gfx.clone(), hw.clone(), lang);
            app.ini = ini.clone();
            let overflow = overflow_of(&mut app, Tab::Play, true);
            assert!(
                overflow <= 0.5,
                "{lang:?} Play tab with Native 4K + Ultra warning overflowed by {overflow:.1} pt"
            );
        }
    }
}
