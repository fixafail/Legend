//! Main `eframe::App` implementation for the Legend Launcher.
//!
//! 4 restrained, crisp C64 / Amiga Workbench tabs:
//! - `PLAY` (Dashboard, LED hardware strip, presets, launch handoff)
//! - `GRAPHICS` (Lossless `settings.ini` editor)
//! - `SYSTEM & CACHE` (Paths, VRAM budget, residency, cache inspector & zip-logs)
//! - `UPDATES & CREDITS` (WinHTTP release checker, SHA-256 updater, GPLv3 credits)

use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};

use egui::{Color32, ColorImage, CornerRadius, Margin, Pos2, Rect, Stroke, TextureHandle, TextureOptions, Ui, Vec2};

use crate::c64_intro::{should_show_cold_intro, spawn_preview_window};
use crate::config::{
    COMMUNITY_URL, ConsoleProfile, DisplayMode, DlssFgBackend, DlssPreset, LEGEND_GIT_SHA,
    LEGEND_VERSION, LauncherConfig, NVIDIA_DLSS_URL, NVIDIA_STREAMLINE_URL, REPO_URL,
    decode_png_rgba, version_badge,
};
use crate::importer::{
    ImportPlan, ImportReport, ImportTargets, SettingsCleanupReport, apply_import,
    clean_settings_ini_with_backup, scan_source,
};
use crate::launcher::{
    LaunchPlan, frame_generation_active, presentation_label, validate_game_exe_readonly,
};
use crate::settings_ini::{
    AUDIO_BUFFER_CHOICES, AUDIO_REVERB_CHOICES, EXPOSURE_CHOICES, FRAME_RATE_CHOICES,
    GraphicsSettings, HUD_PLACEMENT_CHOICES, HUD_SCALE_CHOICES, HardwarePreset, LANGUAGE_CHOICES,
    REFLEX_CHOICES, SHARPENING_CHOICES, SWITCH_CHOICES, SettingsIniAudit, SettingsIniFile,
    TEXTURE_DETAIL_CHOICES, apply_preset, audit_settings_ini, is_ultrawide_resolution,
    low_vram_1440p_class, low_vram_1440p_possible, monitor_aspect_label, monitor_is_ultrawide,
    safe_frame_generation_choices, safe_frame_generator_choices, safe_resolution_choices,
    safe_upscaler_choices, safe_upscaler_mode_choices, sanitize_for_stability, ultrawide_allowed,
    ultrawide_switch_resolution,
};
use crate::system_probe::{
    GpuVendor, HardwareProbe, apply_nvidia_shader_heap_2048_elevated, clear_cache_dir_safely,
    format_bytes, inspect_system, open_with_shell, run_zip_logs,
};
use crate::theme::{
    AMIGA_AMBER, BEVEL_HIGHLIGHT, BEVEL_SHADOW, C64_CYAN, CANVAS_BG, INPUT_BORDER, LED_ERR, LED_OK,
    LED_WARN, LedStatus, PANEL_RAISED, PANEL_RECESSED, TEXT_MUTED, TEXT_PRIMARY, TEXT_SECONDARY,
    FORM_ROW_SPACING, amber_cta_button, apply_workbench_style, callout_banner, combo_row,
    danger_button, led_pill,
    paint_copperbar, section_heading, segment_button, steel_button, tab_button, workbench_card,
    workbench_text_edit,
};
use crate::updater::{
    InstallState, ReleaseInfo, UpdateCheckState, check_latest_release, download_and_stage_release,
    spawn_apply_staged_update,
};

const BANNER_PNG: &[u8] = include_bytes!("../assets/ui/banner.png");
const ICON_PNG: &[u8] = include_bytes!("../assets/ui/icon.png");

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Tab {
    Play,
    Graphics,
    SystemCache,
    UpdatesCredits,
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

pub struct LegendApp {
    tab: Tab,
    cfg: LauncherConfig,
    cfg_path: PathBuf,
    ini: SettingsIniFile,
    ini_path: PathBuf,
    gfx: GraphicsSettings,
    hw: HardwareProbe,
    dirty_settings: bool,
    status_line: String,
    status_is_error: bool,

    banner_tex: Option<TextureHandle>,
    icon_tex: Option<TextureHandle>,

    update_state: Arc<Mutex<UpdateCheckState>>,
    install_state: Arc<Mutex<InstallState>>,
    install_progress_bytes: Arc<AtomicU64>,

    zip_logs_running: Arc<AtomicBool>,
    zip_logs_result: Arc<Mutex<Option<Result<String, String>>>>,

    preview_intro_active: Arc<AtomicBool>,
    confirm_clear: Option<ConfirmClearKind>,
    import_dialog: Option<ImportDialog>,
    settings_audit: SettingsIniAudit,
    settings_audit_dismissed: bool,
    cleanup_dialog: Option<SettingsCleanupDialog>,
    nv_heap_fix_declined: bool,

    /// Set right before closing the egui window to hand off cleanly to `Legend-FAC.exe run ...`.
    pending_launch: Arc<Mutex<Option<LaunchPlan>>>,
}

impl LegendApp {
    pub fn new(
        cc: &eframe::CreationContext<'_>,
        pending_launch: Arc<Mutex<Option<LaunchPlan>>>,
        initial_zoom: f32,
    ) -> Self {
        apply_workbench_style(&cc.egui_ctx);
        // Set responsive zoom ONCE at startup (computed from true Win32 physical
        // monitor metrics in `main.rs`) — never re-mutated from zoomed `monitor_size`
        // inside `update()`, eliminating any frame-lag resize oscillation.
        cc.egui_ctx.set_zoom_factor(initial_zoom);

        let (mut cfg, cfg_path, cfg_existed) = LauncherConfig::load_with_status();
        let ini_path = cfg.resolved_settings_ini();
        let ini_existed = ini_path.is_file();
        let mut ini = SettingsIniFile::load_or_default(&ini_path).unwrap_or_default();
        let mut gfx = GraphicsSettings::from_ini(&ini);
        let hw = inspect_system(&cfg, &gfx.pipeline_cache_dir);

        let mut status_line = "Ready — Protected Mode active · game directory is strictly read-only.".to_owned();
        if hw.gpu_warning.is_some() {
            // A failed probe must not overwrite saved preferences with an unknown GPU's defaults.
            status_line = "D3D12 hardware check failed. Review the GPU warning on the Play tab.".to_owned();
        } else if !cfg_existed && !ini_existed {
            // First run: auto-configure every setting cleanly for the detected GPU, VRAM, RAM & monitor.
            apply_preset(HardwarePreset::AutoRecommended, &hw, &mut cfg, &mut gfx);
            let _ = cfg.save(&cfg_path);
            gfx.apply_to_ini(&mut ini);
            let _ = ini.save(&ini_path);
            status_line = format!(
                "Auto-tuned for {} · {} @ {} FPS (Protected Mode).",
                hw.short_gpu_label(),
                gfx.effective_resolution(),
                cfg.frame_rate_cap,
            );
        } else {
            let fixes = sanitize_for_stability(&hw, &mut cfg, &mut gfx);
            if !fixes.is_empty() {
                let _ = cfg.save(&cfg_path);
                gfx.apply_to_ini(&mut ini);
                let _ = ini.save(&ini_path);
                status_line = format!("Stability Guard auto-repaired {} setting(s).", fixes.len());
            }
        }

        let settings_audit = if ini_existed {
            audit_settings_ini(&ini, &hw)
        } else {
            SettingsIniAudit::default()
        };
        if hw.gpu_warning.is_none() && settings_audit.needs_attention() {
            status_line = format!(
                "settings.ini: {} Click 'Clean settings.ini !' above (verified backup first).",
                settings_audit.short_summary()
            );
        }

        let banner_tex = load_texture(&cc.egui_ctx, "legend_banner", BANNER_PNG);
        let icon_tex = load_texture(&cc.egui_ctx, "legend_icon", ICON_PNG);

        let update_state = Arc::new(Mutex::new(UpdateCheckState::Idle));
        let app = Self {
            tab: Tab::Play,
            cfg,
            cfg_path,
            ini,
            ini_path,
            gfx,
            hw,
            dirty_settings: false,
            status_line,
            status_is_error: false,
            banner_tex,
            icon_tex,
            update_state,
            install_state: Arc::new(Mutex::new(InstallState::Idle)),
            install_progress_bytes: Arc::new(AtomicU64::new(0)),
            zip_logs_running: Arc::new(AtomicBool::new(false)),
            zip_logs_result: Arc::new(Mutex::new(None)),
            preview_intro_active: Arc::new(AtomicBool::new(false)),
            confirm_clear: None,
            import_dialog: None,
            settings_audit,
            settings_audit_dismissed: false,
            cleanup_dialog: None,
            nv_heap_fix_declined: false,
            pending_launch,
        };

        if app.cfg.check_updates_on_startup {
            app.trigger_update_check(cc.egui_ctx.clone());
        }

        app
    }

    fn set_status(&mut self, msg: impl Into<String>, is_error: bool) {
        self.status_line = msg.into();
        self.status_is_error = is_error;
    }

    fn refresh_probe(&mut self) {
        self.hw = inspect_system(&self.cfg, &self.gfx.pipeline_cache_dir);
        self.settings_audit = audit_settings_ini(&self.ini, &self.hw);
    }

    fn reload_ini_from_disk(&mut self) {
        self.ini_path = self.cfg.resolved_settings_ini();
        match SettingsIniFile::load_or_default(&self.ini_path) {
            Ok(ini) => {
                self.gfx = GraphicsSettings::from_ini(&ini);
                self.ini = ini;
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

    fn save_all(&mut self) -> bool {
        if self.hw.gpu_warning.is_none() {
            let _ = sanitize_for_stability(&self.hw, &mut self.cfg, &mut self.gfx);
        }
        if let Err(e) = self.cfg.save(&self.cfg_path) {
            self.set_status(format!("Could not save launcher config: {e}"), true);
            return false;
        }
        self.ini_path = self.cfg.resolved_settings_ini();
        self.gfx.apply_to_ini(&mut self.ini);
        if let Err(e) = self.ini.save(&self.ini_path) {
            self.set_status(format!("Could not save settings.ini: {e}"), true);
            return false;
        }
        self.dirty_settings = false;
        self.refresh_probe();
        self.set_status(format!("Saved {}", self.ini_path.display()), false);
        true
    }

    fn apply_nv_heap_fix_now(&mut self) -> bool {
        let Some(exe) = self.cfg.resolved_runtime_exe() else {
            self.set_status("Could not locate Legend-FAC executable for nv-profile.", true);
            return false;
        };
        match apply_nvidia_shader_heap_2048_elevated(&exe) {
            Ok(true) => {
                self.refresh_probe();
                self.nv_heap_fix_declined = false;
                self.set_status(
                    "NVIDIA shader heap raised to 2048 MiB — protected against 0x887A0005 crashes.",
                    false,
                );
                true
            }
            Ok(false) => {
                self.nv_heap_fix_declined = true;
                self.set_status(
                    "NVIDIA shader heap UAC cancelled — still at 512 MiB default (may crash after long sessions).",
                    true,
                );
                false
            }
            Err(e) => {
                self.nv_heap_fix_declined = true;
                self.set_status(format!("NVIDIA shader heap update failed: {e:#}"), true);
                false
            }
        }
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
    }

    fn handle_launch_click(&mut self, ctx: &egui::Context) {
        if !self.save_all() || self.hw.gpu_warning.is_some() {
            return;
        }
        // Automatically raise NVIDIA's 512 MiB default shader heap to 2048 MiB ONCE before spawning
        // the game child process so the newly spawned process immediately inherits 2048 MiB.
        if self.hw.needs_nvidia_shader_heap_fix() && !self.nv_heap_fix_declined {
            let _ = self.apply_nv_heap_fix_now();
        }
        match LaunchPlan::build(&self.cfg, &self.gfx, self.hw.vram_gib(), self.hw.hags_enabled, false) {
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

    fn draw_header(&mut self, ui: &mut Ui) {
        let banner_h = 134.0;
        let width = ui.available_width();
        let (rect, _) = ui.allocate_exact_size(Vec2::new(width, banner_h), egui::Sense::empty());

        if let Some(tex) = &self.banner_tex {
            // Draw the right-side pixel-art hero composition at full uncropped height
            // (native aspect ratio) and seamlessly extend the left-edge indigo/copperbar
            // band across the remaining left header width so characters are never cropped.
            let tex_size = tex.size_vec2();
            let src_aspect = tex_size.x / tex_size.y.max(1.0);
            let art_w = (rect.height() * src_aspect).min(rect.width());
            let art_left = rect.right() - art_w;
            if art_left > rect.left() {
                let left_rect = Rect::from_min_max(rect.min, Pos2::new(art_left + 1.0, rect.bottom()));
                let left_uv = Rect::from_min_max(Pos2::ZERO, Pos2::new(0.06, 1.0));
                ui.painter().image(tex.id(), left_rect, left_uv, Color32::WHITE);
            }
            let art_rect = Rect::from_min_max(Pos2::new(art_left, rect.top()), rect.max);
            ui.painter().image(
                tex.id(),
                art_rect,
                Rect::from_min_max(Pos2::ZERO, Pos2::new(1.0, 1.0)),
                Color32::WHITE,
            );
        } else {
            ui.painter().rect_filled(rect, CornerRadius::ZERO, PANEL_RECESSED);
        }

        // Smooth graduated left-side scrim so title text pops over the copperbar & grid
        // with zero hard vertical edge against the right-side pixel-art heroes.
        let scrim_w = 540.0_f32.min(rect.width() * 0.52);
        let steps = 12usize;
        let step_w = scrim_w / steps as f32;
        for i in 0..steps {
            let t = i as f32 / steps as f32;
            let alpha = ((1.0 - t * t) * 165.0) as u8;
            let x0 = rect.left() + i as f32 * step_w;
            let x1 = x0 + step_w + 0.5;
            ui.painter().rect_filled(
                Rect::from_min_max(Pos2::new(x0, rect.top()), Pos2::new(x1, rect.bottom())),
                CornerRadius::ZERO,
                Color32::from_rgba_unmultiplied(0x0B, 0x0E, 0x1E, alpha),
            );
        }

        let p = ui.painter();
        p.text(
            Pos2::new(rect.left() + 26.0, rect.top() + 30.0),
            egui::Align2::LEFT_TOP,
            "LEGEND",
            egui::FontId::proportional(32.0),
            TEXT_PRIMARY,
        );

        // Automatic version badge pill beside title.
        let badge = version_badge();
        let badge_pos = Pos2::new(rect.left() + 168.0, rect.top() + 37.0);
        let badge_galley = p.layout_no_wrap(badge, egui::FontId::monospace(11.5), C64_CYAN);
        let badge_rect = Rect::from_min_size(
            badge_pos,
            Vec2::new(badge_galley.size().x + 16.0, 22.0),
        );
        p.rect_filled(
            badge_rect,
            CornerRadius::same(11),
            Color32::from_rgba_unmultiplied(0x11, 0x18, 0x33, 230),
        );
        p.rect_stroke(
            badge_rect,
            CornerRadius::same(11),
            Stroke::new(1.0_f32, C64_CYAN),
            egui::StrokeKind::Inside,
        );
        p.galley(
            Pos2::new(badge_rect.left() + 8.0, badge_rect.center().y - badge_galley.size().y * 0.5),
            badge_galley,
            C64_CYAN,
        );

        p.text(
            Pos2::new(rect.left() + 27.0, rect.top() + 74.0),
            egui::Align2::LEFT_TOP,
            "XBOX SERIES COMPATIBILITY LAYER  ·  NATIVE WORKBENCH LAUNCHER",
            egui::FontId::proportional(11.5),
            TEXT_SECONDARY,
        );

        // Centered clickable Fluxer Community pill in the open top-center header space.
        let link_text = "COMMUNITY · FLUXER  ↗";
        let link_font = egui::FontId::proportional(12.0);
        let link_galley = p.layout_no_wrap(link_text.to_owned(), link_font, TEXT_PRIMARY);
        let pill_w = link_galley.size().x + 36.0;
        let pill_h = 30.0;
        let pill_center_x = rect.center().x;
        let pill_rect = Rect::from_center_size(
            Pos2::new(pill_center_x, rect.top() + 48.0),
            Vec2::new(pill_w, pill_h),
        );
        let link_resp = ui
            .interact(
                pill_rect,
                ui.id().with("header_fluxer_community_link"),
                egui::Sense::click(),
            )
            .on_hover_cursor(egui::CursorIcon::PointingHand)
            .on_hover_text(format!("Join Legend Community ({COMMUNITY_URL})"));
        let hovered = link_resp.hovered();
        let p = ui.painter();
        let pill_bg = if hovered {
            Color32::from_rgba_unmultiplied(0x1D, 0x2B, 0x52, 242)
        } else {
            Color32::from_rgba_unmultiplied(0x11, 0x18, 0x34, 224)
        };
        let pill_border = if hovered { AMIGA_AMBER } else { C64_CYAN };
        p.rect_filled(pill_rect, CornerRadius::same(15), pill_bg);
        p.rect_stroke(
            pill_rect,
            CornerRadius::same(15),
            Stroke::new(if hovered { 1.4_f32 } else { 1.0_f32 }, pill_border),
            egui::StrokeKind::Inside,
        );
        let dot_pos = Pos2::new(pill_rect.left() + 14.0, pill_rect.center().y);
        p.circle_filled(
            dot_pos,
            4.5,
            Color32::from_rgba_unmultiplied(pill_border.r(), pill_border.g(), pill_border.b(), 70),
        );
        p.circle_filled(dot_pos, 3.0, pill_border);
        let text_color = if hovered { AMIGA_AMBER } else { TEXT_PRIMARY };
        let link_galley = p.layout_no_wrap(
            link_text.to_owned(),
            egui::FontId::proportional(12.0),
            text_color,
        );
        p.galley(
            Pos2::new(
                pill_rect.left() + 24.0,
                pill_rect.center().y - link_galley.size().y * 0.5,
            ),
            link_galley,
            text_color,
        );
        if link_resp.clicked() {
            open_with_shell(COMMUNITY_URL);
        }

        // Clean 2px Amiga Copperbar directly under the header banner.
        paint_copperbar(ui, 2.5);

        // Tab strip bar. A newer GitHub release shows as one compact button here
        // (release notes and the verified install live on the UPDATES tab), so it
        // never takes vertical space from the tabs below.
        let available = self
            .update_state
            .lock()
            .ok()
            .and_then(|g| match &*g {
                UpdateCheckState::UpdateAvailable(info) => Some(info.tag.clone()),
                _ => None,
            });
        egui::Frame::new()
            .fill(PANEL_RECESSED)
            .inner_margin(Margin::symmetric(16, 7))
            .stroke(Stroke::new(1.0_f32, BEVEL_SHADOW))
            .show(ui, |ui| {
                ui.horizontal(|ui| {
                    ui.spacing_mut().item_spacing.x = 6.0;
                    if tab_button(ui, "PLAY", self.tab == Tab::Play).clicked() {
                        self.tab = Tab::Play;
                    }
                    if tab_button(ui, "GRAPHICS", self.tab == Tab::Graphics).clicked() {
                        self.tab = Tab::Graphics;
                    }
                    if tab_button(ui, "SYSTEM & CACHE", self.tab == Tab::SystemCache).clicked() {
                        self.tab = Tab::SystemCache;
                    }
                    if tab_button(ui, "UPDATES & CREDITS", self.tab == Tab::UpdatesCredits).clicked() {
                        self.tab = Tab::UpdatesCredits;
                    }

                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if steel_button(ui, "Rescan").clicked() {
                            self.refresh_probe();
                            self.set_status("Hardware, runtime DLLs, and cache refreshed.", false);
                        }
                        if let Some(tag) = &available {
                            let update = ui
                                .add(
                                    egui::Button::new(
                                        egui::RichText::new(format!("Update {tag} ↗"))
                                            .size(12.5)
                                            .strong()
                                            .color(AMIGA_AMBER),
                                    )
                                    .fill(PANEL_RAISED)
                                    .stroke(Stroke::new(1.2_f32, AMIGA_AMBER))
                                    .min_size(Vec2::new(0.0, 32.0)),
                                )
                                .on_hover_text(format!(
                                    "New verified release {tag} (installed: v{LEGEND_VERSION}) — release notes and SHA-256 verified install on the UPDATES tab"
                                ));
                            if update.clicked() {
                                self.tab = Tab::UpdatesCredits;
                            }
                        }
                        if self.settings_audit.needs_attention() && !self.settings_audit_dismissed {
                            let clean_pill = ui
                                .add(
                                    egui::Button::new(
                                        egui::RichText::new("Clean settings.ini !")
                                            .size(12.0)
                                            .strong()
                                            .color(LED_WARN),
                                    )
                                    .fill(PANEL_RAISED)
                                    .stroke(Stroke::new(1.2_f32, LED_WARN))
                                    .min_size(Vec2::new(0.0, 32.0)),
                                )
                                .on_hover_text(format!(
                                    "settings.ini contains foreign or risky overrides: {}\nKeys: {}\nClick to review and clean safely (verified backup first).",
                                    self.settings_audit.short_summary(),
                                    self.settings_audit.preview_keys(16)
                                ));
                            if clean_pill.clicked() {
                                self.cleanup_dialog = Some(SettingsCleanupDialog::Review);
                            }
                        }
                        if self.dirty_settings {
                            if steel_button(ui, "Save Changes").clicked() {
                                self.save_all();
                            }
                            ui.label(
                                egui::RichText::new("Unsaved changes")
                                    .size(11.5)
                                    .color(LED_WARN),
                            );
                        }
                    });
                });
            });
    }

    /// Returns how far the body reaches into the pinned launch bar (`0.0` = clear).
    fn draw_play_tab(&mut self, ui: &mut Ui, ctx: &egui::Context) -> f32 {
        // 1. Live Hardware & Runtime Status LED Pill Strip.
        ui.horizontal_wrapped(|ui| {
            ui.spacing_mut().item_spacing = Vec2::new(8.0, 6.0);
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
            led_pill(
                ui,
                "Engine",
                "Built-in",
                LedStatus::Ok,
                Some("Unified Legend runtime built directly into Legend-FAC.exe (zero external larp.exe required)"),
            );
            led_pill(
                ui,
                "Agility SDK",
                &self
                    .hw
                    .agility_sdk_version
                    .map_or_else(|| "OS Inbox".to_owned(), |v| format!("1.{v}")),
                if self.hw.agility_sdk_version.is_some() {
                    LedStatus::Ok
                } else if self.hw.missing_win10_agility_sdk() {
                    LedStatus::Error
                } else {
                    LedStatus::Warn
                },
                Some("D3D12\\D3D12Core.dll beside Legend-FAC.exe (1.620 required on Windows 10 for Enhanced Barriers)"),
            );
            let upscaler_label = match (self.hw.dlss_present, self.hw.dlss_fg_present, self.hw.fsr_present) {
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
                    Some(
                        "NVIDIA driver shader heap for Legend-FAC.exe. 2048 MiB prevents 0x887A0005 Device Lost crashes; auto-applied once via UAC on launch.",
                    ),
                );
            }
            let warm = !should_show_cold_intro(&self.hw.cache, false);
            led_pill(
                ui,
                "Cache",
                if warm {
                    "Warm · Direct"
                } else {
                    "Cold · C64 Prestart"
                },
                if warm { LedStatus::Ok } else { LedStatus::Info },
                Some(
                    "Warm cache launches larp.exe directly (0 ms delay). Cold cache displays the native 50-Hz C64 prestart only while shaders/pipelines build.",
                ),
            );
        });

        ui.add_space(10.0);

        if let Some(message) = &self.hw.gpu_warning {
            egui::ScrollArea::vertical()
                .id_salt("gpu_preflight")
                .max_height(120.0)
                .show(ui, |ui| callout_banner(ui, LedStatus::Error, message));
            ui.add_space(6.0);
        }

        // 2. Title Executable Selector Card.
        workbench_card(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label(egui::RichText::new("TITLE").size(11.5).strong().color(C64_CYAN))
                    .on_hover_text("Title executable (strictly read-only)");
                let edit = workbench_text_edit(
                    ui,
                    &mut self.cfg.game_exe,
                    r"Select game_scarlett_master.exe...",
                    (ui.available_width() - 110.0).max(200.0),
                );
                if edit.changed() {
                    self.dirty_settings = true;
                }
                if steel_button(ui, "Browse...").clicked()
                    && let Some(path) = rfd::FileDialog::new()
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
                                format!("Title executable set (TitleId {}).", self.cfg.resolved_title_id()),
                                false,
                            );
                        }
                        Err(e) => self.set_status(format!("{e}"), true),
                    }
                }
            });
            ui.add_space(4.0);
            ui.horizontal(|ui| {
                let valid = self.cfg.valid_game_exe().is_some();
                let color = if valid { LED_OK } else { TEXT_MUTED };
                let note = if valid {
                    format!(
                        "Verified · TitleId {} · Game directory is strictly read-only and never modified.",
                        self.cfg.resolved_title_id()
                    )
                } else {
                    "Select your lawfully obtained game_scarlett_master.exe. Legend treats the game directory as strictly read-only.".to_owned()
                };
                ui.label(egui::RichText::new(note).size(11.5).color(color));
            });
        });

        ui.add_space(10.0);

        // 4. Pin Primary Action Bar at the bottom of the PLAY tab FIRST so `LAUNCH LEGEND`
        // can NEVER be pushed off-screen by any warning banner or long path.
        egui::TopBottomPanel::bottom("legend_play_action_bar")
            .frame(egui::Frame::new().fill(CANVAS_BG).inner_margin(Margin {
                left: 0,
                right: 0,
                top: 8,
                bottom: 0,
            }))
            .show_inside(ui, |ui| {
                workbench_card(ui, |ui| {
                    let can_launch = self.cfg.valid_game_exe().is_some()
                        && !self.hw.missing_win10_agility_sdk()
                        && self.hw.gpu_warning.is_none();
                    ui.horizontal(|ui| {
                        let cta = amber_cta_button(ui, "LAUNCH LEGEND", can_launch);
                        if cta.clicked() && can_launch {
                            self.handle_launch_click(ctx);
                        }
                        if !can_launch {
                            let reason = if self.hw.missing_win10_agility_sdk() {
                                "Place D3D12\\D3D12Core.dll (Agility SDK 1.620) beside Legend-FAC.exe (required on Windows 10)"
                            } else if let Some(message) = &self.hw.gpu_warning {
                                message.as_str()
                            } else {
                                "Select game_scarlett_master.exe above to enable launch"
                            };
                            cta.on_hover_text(reason);
                        }

                        ui.add_space(6.0);
                        let preview_running = self.preview_intro_active.load(Ordering::Relaxed);
                        if ui
                            .add_enabled(
                                !preview_running,
                                egui::Button::new(
                                    egui::RichText::new(if preview_running {
                                        "C64 Intro Open..."
                                    } else {
                                        "Preview C64 Intro"
                                    })
                                    .size(12.5)
                                    .color(TEXT_PRIMARY),
                                )
                                .fill(PANEL_RAISED)
                                .stroke(Stroke::new(1.0_f32, C64_CYAN))
                                .min_size(Vec2::new(148.0, 38.0)),
                            )
                            .clicked()
                        {
                            spawn_preview_window(self.preview_intro_active.clone());
                        }

                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            if steel_button(ui, "Open Logs").clicked() {
                                let logs = self.cfg.resolved_logs_dir();
                                let _ = std::fs::create_dir_all(&logs);
                                open_with_shell(&logs.to_string_lossy());
                            }
                            if steel_button(ui, "Open Data Dir").clicked() {
                                let data = self.cfg.resolved_data_dir();
                                let _ = std::fs::create_dir_all(&data);
                                open_with_shell(&data.to_string_lossy());
                            }
                        });
                    });
                });
            });

        // 3. Two-column body: Hardware-Aware Presets (2x2 grid + alerts, left) + Active Summary (right).
        let body_limit = ui.cursor().max.y;
        let body = ui.scope(|ui| ui.columns(2, |cols| {
            cols[0].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "One-Click Hardware-Aware Presets");
                    let mut chosen: Option<HardwarePreset> = None;
                    for pair in HardwarePreset::ALL.chunks(2) {
                        ui.columns(2, |tile_cols| {
                            for (idx, &preset) in pair.iter().enumerate() {
                                tile_cols[idx].vertical(|ui| {
                                    egui::Frame::new()
                                        .fill(PANEL_RAISED)
                                        .corner_radius(CornerRadius::same(4))
                                        .inner_margin(Margin::symmetric(10, 7))
                                        .stroke(Stroke::new(1.0_f32, BEVEL_HIGHLIGHT))
                                        .show(ui, |ui| {
                                            ui.set_min_width(ui.available_width());
                                            ui.horizontal(|ui| {
                                                ui.label(
                                                    egui::RichText::new(preset.title())
                                                        .size(12.5)
                                                        .strong()
                                                        .color(TEXT_PRIMARY),
                                                );
                                                ui.with_layout(
                                                    egui::Layout::right_to_left(egui::Align::Center),
                                                    |ui| {
                                                        if ui
                                                            .add(
                                                                egui::Button::new(
                                                                    egui::RichText::new("Apply")
                                                                        .size(11.5)
                                                                        .color(TEXT_PRIMARY),
                                                                )
                                                                .fill(PANEL_RECESSED)
                                                                .stroke(Stroke::new(1.0_f32, C64_CYAN))
                                                                .min_size(Vec2::new(54.0, 22.0)),
                                                            )
                                                            .clicked()
                                                        {
                                                            chosen = Some(preset);
                                                        }
                                                    },
                                                );
                                            });
                                            ui.add_space(2.0);
                                            ui.add(
                                                egui::Label::new(
                                                    egui::RichText::new(preset.subtitle())
                                                        .size(11.0)
                                                        .color(TEXT_SECONDARY),
                                                )
                                                .wrap(),
                                            );
                                        });
                                });
                            }
                        });
                        ui.add_space(5.0);
                    }
                    if let Some(preset) = chosen {
                        apply_preset(preset, &self.hw, &mut self.cfg, &mut self.gfx);
                        if self.save_all() {
                            self.set_status(format!("Preset applied: {}", preset.title()), false);
                        }
                    }
                });

                // Place NVIDIA / Agility SDK callout in the left column right below the presets
                // so it uses the natural space cleanly without overflowing the summary card.
                if self.hw.missing_win10_agility_sdk() {
                    ui.add_space(6.0);
                    callout_banner(
                        ui,
                        LedStatus::Error,
                        "Windows 10 requires D3D12\\D3D12Core.dll (Agility SDK 1.620) beside Legend-FAC.exe.",
                    );
                } else if self.hw.needs_nvidia_shader_heap_fix() {
                    ui.add_space(6.0);
                    workbench_card(ui, |ui| {
                        ui.horizontal(|ui| {
                            ui.vertical(|ui| {
                                ui.label(
                                    egui::RichText::new("NVIDIA Shader Heap: 512 MiB (Crash Risk)")
                                        .size(12.0)
                                        .strong()
                                        .color(LED_WARN),
                                );
                                ui.label(
                                    egui::RichText::new(
                                        "Auto-raises to 2048 MiB on Launch (1x UAC) to prevent 0x887A0005.",
                                    )
                                    .size(11.0)
                                    .color(TEXT_SECONDARY),
                                );
                            });
                            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                                if steel_button(ui, "Fix Now (2048 MiB)").clicked() {
                                    let _ = self.apply_nv_heap_fix_now();
                                }
                            });
                        });
                    });
                } else if self.settings_audit.needs_attention() && !self.settings_audit_dismissed {
                    ui.add_space(6.0);
                    workbench_card(ui, |ui| {
                        ui.horizontal(|ui| {
                            ui.label(
                                egui::RichText::new("settings.ini: Foreign / Risky Overrides")
                                    .size(12.0)
                                    .strong()
                                    .color(LED_WARN),
                            );
                            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                                if steel_button(ui, "Ignore").clicked() {
                                    self.settings_audit_dismissed = true;
                                }
                                if steel_button(ui, "Clean (Backup)...").clicked() {
                                    self.cleanup_dialog = Some(SettingsCleanupDialog::Review);
                                }
                            });
                        });
                        let summary = self.settings_audit.short_summary();
                        let preview = self.settings_audit.preview_keys(16);
                        let hover = if preview.is_empty() {
                            summary.clone()
                        } else {
                            format!("{summary}\nKeys: {preview}")
                        };
                        ui.add(
                            egui::Label::new(
                                egui::RichText::new(summary).size(11.0).color(TEXT_SECONDARY),
                            )
                            .truncate(),
                        )
                        .on_hover_text(hover);
                    });
                }
            });

            cols[1].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "Active Configuration Summary");
                    egui::Grid::new("play_summary_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(16.0, 3.5))
                        .show(ui, |ui| {
                            summary_line(
                                ui,
                                "Profile & Display",
                                &format!(
                                    "{} · {} · {}",
                                    self.cfg.console.label(),
                                    self.cfg.display_mode.label(),
                                    presentation_label(self.cfg.allow_tearing, &self.gfx.frame_generation)
                                ),
                            );
                            summary_line(ui, "Output Resolution", self.gfx.effective_resolution());
                            summary_line(
                                ui,
                                "Upscaler",
                                &format!("{} ({})", self.gfx.upscaler, self.gfx.upscaler_mode),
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
                                &format!("{} ({})", self.gfx.frame_generation, self.gfx.frame_generator),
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
                                if self.settings_audit.needs_attention() && !self.settings_audit_dismissed {
                                    "Warning · Foreign/Risky settings.ini (Clean Recommended)"
                                } else if self.hw.needs_nvidia_shader_heap_fix() {
                                    "Protected · NVIDIA 2048 MiB Auto-Fix on Launch"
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
                                "Cold Cache -> C64 Shader Prewarm -> Auto-Launch"
                            } else if should_show_cold_intro(&self.hw.cache, false) {
                                "Pipeline Warm -> 50-Hz C64 Intro -> Auto-Launch"
                            } else {
                                "Warm Cache -> Direct Launch (0 ms delay)"
                            };
                            summary_line(ui, "Startup Mode", launch_mode);
                        });
                });
            });
        }));
        (body.response.rect.bottom() - body_limit).max(0.0)
    }

    fn draw_graphics_tab(&mut self, ui: &mut Ui) {
        let mut changed = false;

        ui.columns(2, |cols| {
            // Left column: Display & Upscaling + Frame Pacing / Reflex / FG
            cols[0].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "Display & Upscaling");
                    egui::Grid::new("gfx_display_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(16.0, FORM_ROW_SPACING))
                        .show(ui, |ui| {
                            ui.label(
                                egui::RichText::new("Console Profile")
                                    .size(12.5)
                                    .strong()
                                    .color(TEXT_PRIMARY),
                            )
                            .on_hover_text("Passed via --console (locked to Series S on <= 8 GB VRAM GPUs for stability)");
                            if self.hw.is_low_vram_gpu() {
                                ui.label(
                                    egui::RichText::new("Series S (Auto-Protected <= 8 GB VRAM)")
                                        .size(12.0)
                                        .strong()
                                        .color(C64_CYAN),
                                );
                            } else {
                                ui.horizontal(|ui| {
                                    if segment_button(ui, "Series X", self.cfg.console == ConsoleProfile::SeriesX)
                                        .clicked()
                                    {
                                        self.cfg.console = ConsoleProfile::SeriesX;
                                        changed = true;
                                    }
                                    if segment_button(ui, "Series S", self.cfg.console == ConsoleProfile::SeriesS)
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
                                    .size(12.5)
                                    .strong()
                                    .color(TEXT_PRIMARY),
                            )
                            .on_hover_text("Borderless Fullscreen fills the monitor cleanly with zero black pillarbox bars (Alt+Enter toggles live)");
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

                            let res_choices = safe_resolution_choices(&self.hw, self.cfg.unlock_1440p_low_vram);
                            changed |= combo_row(
                                ui,
                                "gfx_resolution",
                                "Output Resolution",
                                "Verified resolutions within your GPU's safe VRAM limit",
                                &mut self.gfx.resolution,
                                &res_choices,
                            );
                            if self.hw.is_low_vram_gpu() {
                                changed |= self.draw_low_vram_1440p_row(ui);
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

                            let mode_choices = safe_upscaler_mode_choices(&self.hw);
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
                                    "Auto uses NVIDIA's per-mode official default (avoids forcing heavy Preset M onto Quality/DLAA)",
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
                    section_heading(ui, "Frame Pacing, Reflex & Frame Generation");
                    egui::Grid::new("gfx_pacing_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(16.0, FORM_ROW_SPACING))
                        .show(ui, |ui| {
                            changed |= combo_row(
                                ui,
                                "gfx_fps_cap",
                                "Frame Rate Cap",
                                "Passed cleanly via LARP_FRAME_RATE (auto-matched to monitor Hz)",
                                &mut self.cfg.frame_rate_cap,
                                FRAME_RATE_CHOICES,
                            );
                            let tearing_tip = "Tear-Free (default) holds presents to the monitor's refresh: no tearing, \
                                but a fixed refresh. Allow Tearing presents at once: lowest latency, and what \
                                G-SYNC / FreeSync need to follow the frame rate. Frame generation always keeps \
                                tearing allowed (DLSS-G requires v-sync off). Choose Frame Generation and VRR \
                                (Allow Tearing) here before you start: the F10 menu cannot rebuild the swap \
                                chain's tearing flags in a running game.";
                            ui.label(
                                egui::RichText::new("Presentation")
                                    .size(12.5)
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
                                if segment_button(ui, "Allow Tearing", self.cfg.allow_tearing)
                                    .on_hover_text(
                                        "Low latency · required for G-SYNC / FreeSync (VRR). Choose it, and Frame \
                                         Generation, here before you start: switching in the F10 menu does not \
                                         rebuild the swap chain's tearing flags.",
                                    )
                                    .clicked()
                                {
                                    self.cfg.allow_tearing = true;
                                    changed = true;
                                }
                                if frame_generation_active(&self.gfx.frame_generation) {
                                    ui.label(egui::RichText::new("FG: tearing on").size(11.0).color(TEXT_MUTED))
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
                            let fg_factor_choices = safe_frame_generation_choices(&self.hw, &self.gfx.frame_generator);
                            let fg_hint = if self.hw.is_nvidia_blackwell() {
                                "Requires an active upscaler. 3x / 4x DLSS Multi Frame Generation: RTX 50 Blackwell · \
                                 driver/hardware dependent (DLSS or Auto generator, nvngx_dlssg.dll, > 8 GB VRAM); \
                                 FSR / MVFG stay at 2x."
                            } else {
                                "Stable 2x frame generation or Off (requires an active upscaler). 3x / 4x DLSS Multi Frame \
                                 Generation: RTX 50 Blackwell · driver/hardware dependent, with > 8 GB VRAM."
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
                                "Frame Generator Backend",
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
                                    "Uses NVIDIA's official Streamline proxy swapchain + Reflex/PCL when streamline\\ DLLs are installed",
                                    &mut sl_str,
                                    DLSS_FG_BACKEND_CHOICES,
                                ) {
                                    self.cfg.dlss_fg_backend = DlssFgBackend::from_choice(&sl_str);
                                    changed = true;
                                }
                            }
                        });
                });

                // settings.ini actions (every change above is already saved at once).
                ui.add_space(5.0);
                ui.horizontal(|ui| {
                    let target = format!("Target: {}", self.ini_path.display());
                    if steel_button(ui, "Reset to Auto (Safe)").on_hover_text(&target).clicked() {
                        apply_preset(HardwarePreset::AutoRecommended, &self.hw, &mut self.cfg, &mut self.gfx);
                        self.dirty_settings = true;
                        self.save_all();
                        self.set_status("Graphics reset to hardware-safe Auto settings.", false);
                    }
                    if steel_button(ui, "Reload Disk").on_hover_text(&target).clicked() {
                        self.reload_ini_from_disk();
                    }
                    if steel_button(ui, "Save settings.ini").on_hover_text(&target).clicked() {
                        self.save_all();
                    }
                });
            });

            // Right column: Quality, Camera, HUD & Language + Detected Upscaler DLLs
            cols[1].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "Quality, Camera, HUD & Language");
                    egui::Grid::new("gfx_visuals_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(16.0, FORM_ROW_SPACING))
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
                                let mut max_dim_str = self.cfg.max_texture_dim.as_choice().to_owned();
                                const MAX_DIM_CHOICES: &[(&str, &str)] = &[
                                    ("auto", "Auto (Hardware-Check: <=6GB:512 / <=10GB:1024 / >10GB:Off)"),
                                    ("off", "Off (Full Quality)"),
                                    ("1024", "1024 px (6–8 GB VRAM — Mip-Skip)"),
                                    ("512", "512 px (4–6 GB VRAM — Ultra-Low)"),
                                ];
                                if combo_row(
                                    ui,
                                    "gfx_max_tex_dim",
                                    "Max Texture Size (VRAM Guard)",
                                    "Zero-cost mip-skip cap for BCn 2D world textures (auto-enabled on <=10 GB VRAM; leaves UI & RT untouched)",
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
                                "Overlay & Menu Language",
                                "Language for Legend/larp F10 menu and advisor",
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
                                "Audio Buffer (Anti-Crackle)",
                                "Spatial audio ring depth. Increase to High (85 ms) or Safe (128 ms) if you hear audio crackle on CPU-limited laptops or Bluetooth/USB DACs",
                                &mut self.gfx.audio_buffer,
                                AUDIO_BUFFER_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_audio_reverb",
                                "Audio Convolution Reverb",
                                "Optional CPU reverb bypass (Off saves audio-thread CPU on heavily bottlenecked rigs)",
                                &mut self.gfx.audio_reverb,
                                AUDIO_REVERB_CHOICES,
                            );
                        });
                    ui.horizontal_wrapped(|ui| {
                        changed |= ui.checkbox(&mut self.cfg.hdr10, "HDR10")
                            .on_hover_text("Enable HDR in Windows display settings first.")
                            .changed();
                        changed |= ui.add_enabled(
                            self.cfg.hdr10,
                            egui::DragValue::new(&mut self.cfg.hdr_paper_white_nits)
                                .range(crate::config::PAPER_WHITE_RANGE)
                                .prefix("Paper white ")
                                .suffix(" nits"),
                        ).on_hover_text("SDR interface brightness in HDR10 (80–500 nits).").changed();
                        changed |= ui.checkbox(&mut self.cfg.skip_game_intro, "Skip Game Intro")
                            .on_hover_text("Skip the 4K opening intro movie. The C64 prestart still runs on a cold cache or manual prewarm.")
                            .changed();
                    });
                    changed |= ui.checkbox(&mut self.cfg.disable_dof, "Disable Depth of Field (Sharper Distance)")
                        .on_hover_text("Keep the camera in focus at all distances, including cinematic scenes.")
                        .changed();
                });

                ui.add_space(10.0);

                workbench_card(ui, |ui| {
                    section_heading(ui, "Detected Upscaler & Frame-Gen Libraries");
                    ui.horizontal_wrapped(|ui| {
                        led_pill(
                            ui,
                            "DLSS SR",
                            if self.hw.dlss_present { "Found" } else { "Not Found" },
                            if self.hw.dlss_present { LedStatus::Ok } else { LedStatus::Warn },
                            Some("nvngx_dlss.dll (NVIDIA DLSS Super Resolution)"),
                        );
                        led_pill(
                            ui,
                            "DLSS FG",
                            if self.hw.dlss_fg_present { "Found" } else { "Not Found" },
                            if self.hw.dlss_fg_present { LedStatus::Ok } else { LedStatus::Warn },
                            Some("nvngx_dlssg.dll (NVIDIA DLSS Frame Generation)"),
                        );
                        let (sl_label, sl_status, sl_tip) = match (self.hw.streamline_present, self.hw.hags_enabled) {
                            (true, true) => (
                                "Found (Official FG)",
                                LedStatus::Ok,
                                "Streamline SDK + Windows HAGS active — official NVIDIA DLSS-G pipeline ready",
                            ),
                            (true, false) => (
                                "Needs HAGS",
                                LedStatus::Warn,
                                "Streamline DLLs found, but Windows Hardware-Accelerated GPU Scheduling (HAGS) is Off — enable HAGS in Windows Graphics Settings + reboot for official Streamline DLSS-G; Direct NGX fallback is used meanwhile",
                            ),
                            (false, _) => (
                                "Optional",
                                LedStatus::Info,
                                "sl.interposer.dll + sl.common/dlss_g/reflex/pcl in streamline\\ enables NVIDIA's official DLSS-G pipeline (requires Windows HAGS)",
                            ),
                        };
                        led_pill(ui, "Streamline", sl_label, sl_status, Some(sl_tip));
                        led_pill(
                            ui,
                            "FSR",
                            if self.hw.fsr_present { "Found" } else { "Not Found" },
                            if self.hw.fsr_present { LedStatus::Ok } else { LedStatus::Warn },
                            Some("fsr\\amd_fidelityfx_loader_dx12.dll (AMD FSR 3.1 / 4 upscaling and frame generation)"),
                        );
                    });

                    if self.hw.gpu_vendor == GpuVendor::Nvidia
                        && (!self.hw.dlss_present || !self.hw.dlss_fg_present || !self.hw.streamline_present)
                    {
                        let dlss_target = self
                            .cfg
                            .resolved_dlss_dir()
                            .unwrap_or_else(|| self.cfg.resolved_runtime_root().join("dlss"));
                        let sl_target = self.cfg.resolved_runtime_root().join("streamline");
                        ui.add_space(6.0);
                        let (msg, detail) = if !self.hw.dlss_present {
                            (
                                "NVIDIA DLSS not installed — FSR works out of the box.",
                                "For best NVIDIA DLSS quality, download nvngx_dlss.dll (and optional nvngx_dlssg.dll + Streamline SDK for official DLSS-G) into the dlss\\ / streamline\\ folders, then click Rescan.",
                            )
                        } else {
                            (
                                "Official DLSS-G pipeline: add nvngx_dlssg.dll + Streamline SDK.",
                                "For NVIDIA's official DLSS Frame Generation pipeline, copy nvngx_dlssg.dll into dlss\\ and Streamline SDK DLLs (sl.interposer/common/dlss_g/reflex/pcl) into streamline\\, then click Rescan.",
                            )
                        };
                        let paths = format!(
                            "{detail}\n\nDLSS: {}\nStreamline: {}",
                            dlss_target.display(),
                            sl_target.display()
                        );
                        ui.label(egui::RichText::new(msg).size(11.5).color(TEXT_SECONDARY))
                            .on_hover_text(&paths);
                        ui.add_space(2.0);
                        ui.horizontal_wrapped(|ui| {
                            if !self.hw.dlss_present
                                && steel_button(ui, "Get DLSS ↗")
                                    .on_hover_text(NVIDIA_DLSS_URL)
                                    .clicked()
                            {
                                open_with_shell(NVIDIA_DLSS_URL);
                            }
                            if (!self.hw.dlss_fg_present || !self.hw.streamline_present)
                                && steel_button(ui, "Get Streamline ↗")
                                    .on_hover_text(NVIDIA_STREAMLINE_URL)
                                    .clicked()
                            {
                                open_with_shell(NVIDIA_STREAMLINE_URL);
                            }
                            if steel_button(ui, "dlss\\ Folder").on_hover_text(&paths).clicked() {
                                let _ = std::fs::create_dir_all(&dlss_target);
                                open_with_shell(&dlss_target.to_string_lossy());
                            }
                            if (!self.hw.streamline_present)
                                && steel_button(ui, "streamline\\ Folder").on_hover_text(&paths).clicked()
                            {
                                let _ = std::fs::create_dir_all(&sl_target);
                                open_with_shell(&sl_target.to_string_lossy());
                            }
                        });
                    }
                });
            });
        });

        if changed {
            self.dirty_settings = true;
            self.save_all();
        }
    }

    /// GRAPHICS tab "Aspect" row: switches the output resolution between the
    /// best 16:9 size and the runtime's native ultrawide size closest to the
    /// detected monitor (21:9 / 32:10 / 32:9). Ultrawide is not a setting of its
    /// own: the runtime turns native ultrawide output on from `resolution`.
    fn draw_ultrawide_row(&mut self, ui: &mut Ui) -> bool {
        let mut changed = false;
        let (mon_w, mon_h) = (self.hw.monitor_width, self.hw.monitor_height);
        let monitor_uw = monitor_is_ultrawide(mon_w, mon_h);
        let allowed = ultrawide_allowed(&self.hw);
        let active = is_ultrawide_resolution(&self.gfx.resolution);
        let tip = "Ultrawide renders the game natively at 3440x1440 (21:9), 3840x1200 (32:10) or 5120x1440 \
            (32:9), matched to your monitor. \
            On a 16:9 monitor an ultrawide image is letterboxed. Needs >= 14 GB VRAM.";
        ui.label(egui::RichText::new("Aspect").size(12.5).strong().color(TEXT_PRIMARY))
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
                ("Monitor not detected".to_owned(), TEXT_MUTED)
            } else if monitor_uw && !active && allowed {
                (format!("{} monitor detected", monitor_aspect_label(mon_w, mon_h)), C64_CYAN)
            } else if active && !monitor_uw {
                ("Letterboxed on 16:9".to_owned(), AMIGA_AMBER)
            } else {
                (format!("{} monitor", monitor_aspect_label(mon_w, mon_h)), TEXT_MUTED)
            };
            ui.label(egui::RichText::new(hint).size(11.0).color(color))
                .on_hover_text(format!("Primary monitor: {mon_w}x{mon_h}"));
        });
        ui.end_row();
        changed
    }

    /// GRAPHICS tab row for <= 8 GB GPUs: the experimental, default-off 1440p
    /// override. Switching it on selects 2560x1440 with Performance upscaling;
    /// the stability guard keeps DLSS / FSR on and frame generation off while
    /// it is in use, and clamps back to 1080p when it is switched off.
    fn draw_low_vram_1440p_row(&mut self, ui: &mut Ui) -> bool {
        let mut changed = false;
        let possible = low_vram_1440p_possible(&self.hw);
        let disabled_why = if low_vram_1440p_class(&self.hw) {
            "Needs DLSS or FSR installed to render below 1440p"
        } else {
            "Only for the 8 GB class (7.5 to 10 GB VRAM): cards with less stay protected at 1080p"
        };
        let tip = "Unlock 1440p on 8 GB VRAM (Experimental — use with DLSS/FSR Performance). \
            1440p output needs more VRAM than the 8 GB safe budget: Legend keeps DLSS or FSR on at \
            Performance (or Ultra Performance) and Frame Generation off while it is in use. \
            Expect texture pop-in, stutter, or a device-lost crash when VRAM runs out; switch it \
            off again if that happens.";
        ui.label(egui::RichText::new("VRAM Override").size(12.5).strong().color(TEXT_PRIMARY))
            .on_hover_text(tip);
        ui.vertical(|ui| {
            let mut unlock = self.cfg.unlock_1440p_low_vram;
            let toggle = ui
                .add_enabled(
                    possible || unlock,
                    egui::Checkbox::new(&mut unlock, "Unlock 1440p on 8 GB (Experimental)"),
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
                    egui::RichText::new("Over the 8 GB budget: Performance upscaling, no FG; may stutter or crash")
                        .size(11.0)
                        .color(AMIGA_AMBER),
                )
                .on_hover_text(tip);
            }
        });
        ui.end_row();
        changed
    }

    fn change_cache(&mut self, folder: Option<PathBuf>) {
        let mut cfg = self.cfg.clone();
        match cfg.choose_cache(folder.as_deref()).and_then(|_| cfg.save(&self.cfg_path)) {
            Ok(()) => {
                self.cfg = cfg;
                self.refresh_probe();
                self.set_status("Cache path saved. Existing files stay in place.".to_owned(), false);
            }
            Err(e) => self.set_status(format!("Cannot change cache folder: {e}"), true),
        }
    }

    fn draw_system_cache_tab(&mut self, ui: &mut Ui, ctx: &egui::Context) {
        ui.columns(2, |cols| {
            // Left column: Auto-managed read-only storage & runtime paths (prevents accidental misconfiguration)
            cols[0].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "Storage & Runtime Paths");
                    ui.label(
                        egui::RichText::new(
                            "Choose a dedicated cache folder on an SSD. Changing the path leaves existing files in place.",
                        )
                        .size(11.5)
                        .color(TEXT_SECONDARY),
                    );
                    ui.add_space(4.0);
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
                    ui.add_space(8.0);
                    ui.horizontal_wrapped(|ui| {
                        ui.spacing_mut().item_spacing.x = 5.0;
                        if steel_button(ui, "Open Data").clicked() {
                            let data = self.cfg.resolved_data_dir();
                            let _ = std::fs::create_dir_all(&data);
                            open_with_shell(&data.to_string_lossy());
                        }
                        if steel_button(ui, "Open Logs").clicked() {
                            let logs = self.cfg.resolved_logs_dir();
                            let _ = std::fs::create_dir_all(&logs);
                            open_with_shell(&logs.to_string_lossy());
                        }
                        if steel_button(ui, "Open Cache Dir").clicked() {
                            match self.cfg.checked_cache_dir().and_then(|dir| {
                                std::fs::create_dir_all(&dir)?;
                                Ok(dir)
                            }) {
                                Ok(dir) => open_with_shell(&dir.to_string_lossy()),
                                Err(e) => self.set_status(format!("Cannot open cache folder: {e}"), true),
                            }
                        }
                        if steel_button(ui, "Choose Cache Folder...").clicked()
                            && let Some(path) = rfd::FileDialog::new().set_title("Choose Cache Folder").pick_folder()
                        {
                            self.change_cache(Some(path));
                        }
                        if steel_button(ui, "Reset Default")
                            .on_hover_text("Use automatic cache selection again. No files are deleted.")
                            .clicked()
                        {
                            self.change_cache(None);
                        }
                    });
                });

                ui.add_space(10.0);

                workbench_card(ui, |ui| {
                    section_heading(ui, "Import Saves & Settings");
                    ui.label(
                        egui::RichText::new(
                            "Bring savegames, settings.ini and controls.ini over from another Legend- or \
                             larp-compatible installation. The source is only read; you review every item \
                             first, and anything replaced is backed up to data\\backups.",
                        )
                        .size(11.5)
                        .color(TEXT_SECONDARY),
                    );
                    ui.add_space(6.0);
                    ui.horizontal_wrapped(|ui| {
                        if steel_button(ui, "Import from Another Install...")
                            .on_hover_text("Pick the other installation's folder, its data folder, or its title folder")
                            .clicked()
                        {
                            self.pick_import_source();
                        }
                        let backups = ImportTargets::for_config(&self.cfg).backups_root;
                        if backups.is_dir()
                            && steel_button(ui, "Open Backups")
                                .on_hover_text(backups.display().to_string())
                                .clicked()
                        {
                            open_with_shell(&backups.to_string_lossy());
                        }
                    });
                });
            });

            // Right column: Automatic Stability Guard + Cache Inspector
            cols[1].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "Automatic Stability Guard");
                    egui::Grid::new("sys_guard_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(16.0, 7.0))
                        .show(ui, |ui| {
                            let nv_status = match self.hw.gpu_vendor {
                                GpuVendor::Nvidia => self
                                    .hw
                                    .nvidia_shader_heap_label()
                                    .unwrap_or_else(|| "Unknown (NVAPI unavailable)".to_owned()),
                                _ => "Not required (Non-NVIDIA GPU)".to_owned(),
                            };
                            summary_row(ui, "NVIDIA Shader Heap", &nv_status);
                            summary_row(
                                ui,
                                "VRAM Management",
                                "Auto (Driver Budget · Protected)",
                            );
                            summary_row(
                                ui,
                                "Pipeline Commit Guard",
                                "Safe (keep_graphics_pipelines = Off)",
                            );
                            summary_row(
                                ui,
                                "GPU Timing Overhead",
                                "Disabled (Full Performance)",
                            );
                            let agility_txt = self
                                .hw
                                .agility_sdk_version
                                .map_or_else(|| "OS Inbox".to_owned(), |v| format!("Agility SDK 1.{v} (OK)"));
                            summary_row(ui, "Direct3D 12 Runtime", &agility_txt);
                        });

                    if self.hw.needs_nvidia_shader_heap_fix() {
                        ui.add_space(8.0);
                        callout_banner(
                            ui,
                            LedStatus::Warn,
                            "NVIDIA default 512 MiB shader heap can trigger 0x887A0005 crashes after loading many world pipelines. Click below or launch to raise to 2048 MiB once.",
                        );
                        ui.add_space(6.0);
                        if steel_button(ui, "Fix NVIDIA Shader Heap Now (2048 MiB)").clicked() {
                            let _ = self.apply_nv_heap_fix_now();
                        }
                    } else {
                        ui.add_space(6.0);
                        ui.label(
                            egui::RichText::new(
                                "Crash-prone memory, commit, and driver knobs are managed automatically to prevent device-lost errors across all GPUs.",
                            )
                            .size(11.0)
                            .color(TEXT_MUTED),
                        );
                    }
                });

                ui.add_space(10.0);

                workbench_card(ui, |ui| {
                    section_heading(ui, "Cache Inspector & Diagnostic Logs");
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
                        if danger_button(ui, "Clear Shader Cache").clicked() {
                            self.confirm_clear = Some(ConfirmClearKind::Shaders);
                        }
                        if danger_button(ui, "Clear Pipeline Cache").clicked() {
                            self.confirm_clear = Some(ConfirmClearKind::Pipelines);
                        }
                        let zip_busy = self.zip_logs_running.load(Ordering::Relaxed);
                        let zip_enabled = !zip_busy;
                        let zip_btn = ui.add_enabled(
                            zip_enabled,
                            egui::Button::new(
                                egui::RichText::new(if zip_busy {
                                    "Packaging Logs..."
                                } else {
                                    "Package Logs"
                                })
                                .size(12.5)
                                .color(if zip_enabled { TEXT_PRIMARY } else { TEXT_MUTED }),
                            )
                            .fill(if zip_enabled { PANEL_RAISED } else { PANEL_RECESSED })
                            .stroke(Stroke::new(
                                1.0_f32,
                                if zip_enabled { C64_CYAN } else { INPUT_BORDER },
                            ))
                            .min_size(Vec2::new(0.0, 32.0)),
                        );
                        if zip_btn.clicked() {
                            self.trigger_zip_logs(ctx.clone());
                        }
                    });
                    ui.add_space(4.0);
                    ui.label(
                        egui::RichText::new(
                            "Cache clearing deletes only derived shader/pipeline files — saves, settings.ini, and game folder stay untouched.",
                        )
                        .size(11.0)
                        .color(TEXT_MUTED),
                    );
                });
            });
        });
    }

    fn draw_updates_credits_tab(&mut self, ui: &mut Ui, ctx: &egui::Context) {
        ui.columns(2, |cols| {
            // Left column: Updates
            cols[0].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "Version & Verified GitHub Updates");
                    ui.horizontal(|ui| {
                        ui.label(
                            egui::RichText::new(format!("Installed:  v{LEGEND_VERSION} · {LEGEND_GIT_SHA}"))
                                .size(13.0)
                                .strong()
                                .color(TEXT_PRIMARY),
                        );
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            if steel_button(ui, "Check Now").clicked() {
                                self.trigger_update_check(ctx.clone());
                            }
                        });
                    });
                    ui.add_space(4.0);
                    if ui
                        .checkbox(
                            &mut self.cfg.check_updates_on_startup,
                            egui::RichText::new(
                                "Check GitHub releases on startup (non-blocking HTTPS)",
                            )
                            .color(TEXT_PRIMARY),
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
                            callout_banner(ui, LedStatus::Info, "Click 'Check Now' to query GitHub releases.");
                        }
                        UpdateCheckState::Checking => {
                            callout_banner(ui, LedStatus::Info, "Checking GitHub releases via native WinHTTP...");
                        }
                        UpdateCheckState::NoReleasePublished => {
                            callout_banner(
                                ui,
                                LedStatus::Info,
                                "No public release published yet on fixafail/Legend.",
                            );
                        }
                        UpdateCheckState::UpToDate { latest_tag, notes } => {
                            callout_banner(
                                ui,
                                LedStatus::Ok,
                                &format!("Legend is up to date (latest release: {latest_tag})."),
                            );
                            if !notes.trim().is_empty() {
                                ui.add_space(6.0);
                                egui::ScrollArea::vertical().max_height(150.0).show(ui, |ui| {
                                    ui.label(egui::RichText::new(notes.trim()).size(11.5).color(TEXT_SECONDARY));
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
                                    "New verified release available: {} (SHA-256 checksum: {})",
                                    release.tag,
                                    if release.checksum_asset.is_some() {
                                        "Present"
                                    } else {
                                        "Missing — auto-install disabled"
                                    }
                                ),
                            );
                            ui.add_space(8.0);
                            if !release.notes.trim().is_empty() {
                                ui.label(egui::RichText::new("Release Notes").size(12.0).strong().color(C64_CYAN));
                                egui::Frame::new()
                                    .fill(CANVAS_BG)
                                    .corner_radius(CornerRadius::same(4))
                                    .inner_margin(Margin::same(10))
                                    .stroke(Stroke::new(1.0_f32, BEVEL_HIGHLIGHT))
                                    .show(ui, |ui| {
                                        egui::ScrollArea::vertical().max_height(140.0).show(ui, |ui| {
                                            ui.label(
                                                egui::RichText::new(release.notes.trim())
                                                    .size(11.5)
                                                    .color(TEXT_PRIMARY),
                                            );
                                        });
                                    });
                                ui.add_space(8.0);
                            }
                            ui.horizontal(|ui| {
                                let can_install =
                                    release.zip_asset.is_some() && release.checksum_asset.is_some();
                                if amber_cta_button(ui, "Download & Install Update", can_install).clicked()
                                    && can_install
                                {
                                    self.trigger_verified_install(release.clone(), ctx.clone());
                                }
                                if steel_button(ui, "Open on GitHub").clicked() {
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
                            ui.add_space(8.0);
                            ui.label(egui::RichText::new(stage).size(12.0).color(C64_CYAN));
                            let frac = if bytes_total > 0 {
                                (done as f32 / bytes_total as f32).clamp(0.0, 1.0)
                            } else {
                                0.0
                            };
                            ui.add(
                                egui::ProgressBar::new(frac)
                                    .text(format!("{} / {}", format_bytes(done), format_bytes(bytes_total))),
                            );
                        }
                        InstallState::StagedReady {
                            staging_dir,
                            files_count,
                            relaunching,
                        } => {
                            ui.add_space(8.0);
                            callout_banner(
                                ui,
                                LedStatus::Ok,
                                &format!(
                                    "Verified {files_count} files in {} ({}). User settings, saves, and game folder remain untouched.",
                                    staging_dir.display(),
                                    if relaunching { "applying & relaunching..." } else { "ready" }
                                ),
                            );
                        }
                        InstallState::Failed(err) => {
                            ui.add_space(8.0);
                            callout_banner(ui, LedStatus::Error, &format!("Update aborted: {err}"));
                        }
                    }
                });
            });

            // Right column: Credits & GPL-3.0-or-later License
            cols[1].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "Credits, Upstream Foundations & License");
                    ui.horizontal(|ui| {
                        if let Some(icon) = &self.icon_tex {
                            ui.image((icon.id(), Vec2::splat(58.0)));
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
                            ui.add_space(4.0);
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
                        .min_col_width(135.0)
                        .max_col_width(420.0)
                        .spacing(Vec2::new(14.0, 7.0))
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
                                "Offline RDNA 2 differential oracle, DXIL optimizer, VRAM/RAM resilience & Workbench launcher.",
                            );
                        });
                });
            });
        });
    }

    /// Asks for the other installation's folder and scans it (read-only).
    fn pick_import_source(&mut self) {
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
                            egui::RichText::new(format!("From: {}", from.display())).size(12.5).color(TEXT_PRIMARY),
                        )
                        .truncate(),
                    )
                    .on_hover_text(from.display().to_string());
                    ui.add_space(6.0);
                    for item in &mut plan.items {
                        ui.checkbox(
                            &mut item.selected,
                            egui::RichText::new(item.kind.label()).size(12.5).strong().color(TEXT_PRIMARY),
                        )
                        .on_hover_text(format!("{}\n→ {}", item.source.display(), item.target.display()));
                        ui.indent(item.kind.label(), |ui| {
                            ui.add(
                                egui::Label::new(
                                    egui::RichText::new(format!("{} → {}", item.summary(), item.target.display()))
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
                        "The source is only read. Files that would be replaced are copied to \
                         data\\backups\\import-<time>\\ and verified first; saves are merged (nothing is \
                         deleted); settings.ini takes only valid, machine-independent settings and is \
                         checked by the Stability Guard for this PC.",
                    );
                    ui.add_space(10.0);
                    ui.horizontal(|ui| {
                        if amber_cta_button(ui, "Import (Backup First)", plan.any_selected()).clicked()
                            && plan.any_selected()
                        {
                            run_import = true;
                        }
                        if steel_button(ui, "Cancel").clicked() {
                            keep_open = false;
                        }
                    });
                }
                ImportDialog::Done(report) => {
                    callout_banner(ui, LedStatus::Ok, &format!("Imported: {}", report.imported.join(" · ")));
                    ui.add_space(6.0);
                    match &report.backup_dir {
                        Some(dir) => {
                            ui.horizontal(|ui| {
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
                            });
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
                                "• {} unknown key(s) from another build (ignored by Legend):",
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
                                    egui::RichText::new(preview).size(11.0).monospace().color(TEXT_SECONDARY),
                                )
                                .wrap(),
                            );
                        });
                    }
                    if !self.settings_audit.low_vram_risky_overrides.is_empty() {
                        ui.add_space(4.0);
                        ui.label(
                            egui::RichText::new(format!(
                                "• {} risky <=8 GB texture/VRAM override(s) (can cause sharp/blurry flicker):",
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
                                    egui::RichText::new(preview).size(11.0).monospace().color(TEXT_SECONDARY),
                                )
                                .wrap(),
                            );
                        });
                    }
                    if !self.settings_audit.untested_overrides.is_empty() {
                        ui.add_space(4.0);
                        ui.label(
                            egui::RichText::new(format!(
                                "• {} total non-default [untested] override(s) will reset to title defaults.",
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
                        "Your current settings.ini is copied to data\\backups\\settings-cleanup-<time>\\ \
                         and byte-verified before anything is written. Valid Legend [picture] and [layer] \
                         settings are kept, foreign/untested entries are removed, and the Stability Guard \
                         checks the result for this GPU.",
                    );
                    ui.add_space(10.0);
                    ui.horizontal(|ui| {
                        if amber_cta_button(ui, "Clean (Backup First)", true).clicked() {
                            run_cleanup = true;
                        }
                        if steel_button(ui, "Ignore for Now").clicked() {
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
                            "Cleaned settings.ini: kept {} valid setting(s), removed {} foreign/untested entry(s), {} Stability Guard repair(s).",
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

                    let mut notes: Vec<String> = Vec::new();
                    notes.extend(
                        report
                            .removed_unknown
                            .iter()
                            .map(|s| format!("removed foreign key: {s}")),
                    );
                    notes.extend(
                        report
                            .removed_untested
                            .iter()
                            .map(|s| format!("reset [untested]: {s}")),
                    );
                    notes.extend(
                        report
                            .repairs
                            .iter()
                            .map(|s| format!("Stability Guard: {s}")),
                    );
                    if !notes.is_empty() {
                        ui.add_space(6.0);
                        egui::ScrollArea::vertical().max_height(150.0).show(ui, |ui| {
                            for note in &notes {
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

        if run_cleanup {
            let targets = ImportTargets::for_config(&self.cfg);
            let mut next_cfg = self.cfg.clone();
            match clean_settings_ini_with_backup(&self.ini_path, &targets, &self.hw, &mut next_cfg) {
                Ok((cleaned, report)) => {
                    self.cfg = next_cfg;
                    if let Err(e) = self.cfg.save(&self.cfg_path) {
                        self.set_status(format!("settings.ini cleaned, but saving launcher config failed: {e}"), true);
                    } else {
                        let backup = report
                            .backup_dir
                            .as_ref()
                            .map_or_else(String::new, |d| format!(" · backup: {}", d.display()));
                        self.set_status(format!("Cleaned settings.ini safely{backup}"), false);
                    }
                    self.gfx = GraphicsSettings::from_ini(&cleaned);
                    self.ini = cleaned;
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
                    "Your saves, settings.ini, and read-only game directory will NOT be touched. Next launch will rebuild this cache (showing the C64 prestart while compiling).",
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
                                    format!("Cleared {removed} cached file(s) from {}", target_dir.display()),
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
}

impl LegendApp {
    /// Draws every panel of one frame and returns how far (in points) the active
    /// tab's content reaches past the space it has (`0.0` = fits with no clipping
    /// and no scrollbar). Used by `update` and by the headless layout test.
    fn draw_frame(&mut self, ctx: &egui::Context) -> f32 {
        egui::TopBottomPanel::top("legend_top_header")
            .frame(egui::Frame::new().fill(CANVAS_BG).inner_margin(Margin::ZERO))
            .show(ctx, |ui| {
                self.draw_header(ui);
            });

        egui::TopBottomPanel::bottom("legend_status_footer")
            .frame(
                egui::Frame::new()
                    .fill(PANEL_RECESSED)
                    .inner_margin(Margin::symmetric(16, 6))
                    .stroke(Stroke::new(1.0_f32, BEVEL_HIGHLIGHT)),
            )
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    ui.label(
                        egui::RichText::new(format!(
                            "LEGEND {}  ·  GPL-3.0-or-later",
                            version_badge()
                        ))
                        .size(11.0)
                        .color(TEXT_MUTED),
                    );
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        let color = if self.status_is_error {
                            LED_ERR
                        } else {
                            TEXT_SECONDARY
                        };
                        ui.label(egui::RichText::new(&self.status_line).size(11.5).color(color));
                    });
                });
            });

        let mut overflow = 0.0_f32;
        egui::CentralPanel::default()
            .frame(
                egui::Frame::new()
                    .fill(CANVAS_BG)
                    .inner_margin(Margin::symmetric(18, 12)),
            )
            .show(ctx, |ui| {
                let space = ui.max_rect();
                let tab_overflow = match self.tab {
                    Tab::Play => self.draw_play_tab(ui, ctx),
                    Tab::Graphics => {
                        self.draw_graphics_tab(ui);
                        0.0
                    }
                    Tab::SystemCache => {
                        self.draw_system_cache_tab(ui, ctx);
                        0.0
                    }
                    Tab::UpdatesCredits => {
                        self.draw_updates_credits_tab(ui, ctx);
                        0.0
                    }
                };
                let used = ui.min_rect();
                overflow = tab_overflow
                    .max(used.bottom() - space.bottom())
                    .max(used.right() - space.right())
                    .max(0.0);
            });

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

        // Keep UI responsive during background download progress.
        if let Ok(guard) = self.install_state.lock()
            && matches!(*guard, InstallState::Working { .. })
        {
            ctx.request_repaint_after(std::time::Duration::from_millis(80));
        }
        let _ = (AMIGA_AMBER, BEVEL_SHADOW, LED_OK, LED_WARN);
    }

    fn on_exit(&mut self, _gl: Option<&eframe::glow::Context>) {
        if self.dirty_settings {
            let new_ini = self.cfg.resolved_settings_ini();
            if new_ini != self.ini_path && new_ini.is_file() {
                let _ = self.cfg.save(&self.cfg_path);
            } else {
                let _ = self.save_all();
            }
        }
    }
}

fn summary_row(ui: &mut Ui, label: &str, value: &str) {
    ui.label(egui::RichText::new(label).size(12.0).color(TEXT_SECONDARY));
    ui.add(egui::Label::new(egui::RichText::new(value).size(12.0).strong().color(TEXT_PRIMARY)).wrap());
    ui.end_row();
}

/// A summary row whose value stays on one line (truncated, full text on hover).
fn summary_line(ui: &mut Ui, label: &str, value: &str) {
    ui.label(egui::RichText::new(label).size(12.0).color(TEXT_SECONDARY));
    ui.add(egui::Label::new(egui::RichText::new(value).size(12.0).strong().color(TEXT_PRIMARY)).truncate())
        .on_hover_text(value);
    ui.end_row();
}

fn managed_path_row(ui: &mut Ui, label: &str, resolved: &str) {
    ui.label(egui::RichText::new(label).size(12.0).strong().color(TEXT_PRIMARY));
    ui.add_space(2.0);
    egui::Frame::new()
        .fill(PANEL_RECESSED)
        .corner_radius(CornerRadius::same(3))
        .inner_margin(Margin::symmetric(8, 5))
        .stroke(Stroke::new(1.0_f32, INPUT_BORDER))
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
        fn for_layout_test(cfg: LauncherConfig, gfx: GraphicsSettings, hw: HardwareProbe) -> Self {
            Self {
                tab: Tab::Play,
                cfg,
                cfg_path: PathBuf::from("legend-launcher.layout-test.json"),
                ini: SettingsIniFile::default(),
                ini_path: PathBuf::from(r"C:\Legend\data\7952987A\settings.ini"),
                gfx,
                hw,
                dirty_settings: true,
                status_line: "Stability Guard auto-repaired 3 setting(s) — layout test status line.".to_owned(),
                status_is_error: false,
                banner_tex: None,
                icon_tex: None,
                update_state: Arc::new(Mutex::new(UpdateCheckState::Idle)),
                install_state: Arc::new(Mutex::new(InstallState::Idle)),
                install_progress_bytes: Arc::new(AtomicU64::new(0)),
                zip_logs_running: Arc::new(AtomicBool::new(false)),
                zip_logs_result: Arc::new(Mutex::new(None)),
                preview_intro_active: Arc::new(AtomicBool::new(false)),
                confirm_clear: None,
                import_dialog: None,
                settings_audit: SettingsIniAudit::default(),
                settings_audit_dismissed: false,
                cleanup_dialog: None,
                nv_heap_fix_declined: false,
                pending_launch: Arc::new(Mutex::new(None)),
            }
        }
    }

    /// Lays `tab` out headlessly on the fixed `DESIGN_WIDTH x DESIGN_HEIGHT` canvas
    /// every monitor maps to (`compute_responsive_scale` only changes the zoom) and
    /// returns the worst overflow over a few frames (grids settle on frame two).
    fn overflow_of(app: &mut LegendApp, tab: Tab) -> f32 {
        let ctx = egui::Context::default();
        apply_workbench_style(&ctx);
        app.tab = tab;
        let mut worst = 0.0_f32;
        for _ in 0..3 {
            let input = egui::RawInput {
                screen_rect: Some(Rect::from_min_size(Pos2::ZERO, Vec2::new(DESIGN_WIDTH, DESIGN_HEIGHT))),
                ..Default::default()
            };
            let _ = ctx.run(input, |ctx| worst = app.draw_frame(ctx));
        }
        worst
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
                    hags_enabled: true,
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
        let mut failures = Vec::new();
        for (name, hw) in worst_case_profiles() {
            for banner in [false, true] {
                // Worst case with the banner: the experimental 1440p override (and its
                // warning line) is on as well; it only shows on <= 8 GB GPUs.
                let cfg = LauncherConfig {
                    unlock_1440p_low_vram: banner,
                    hdr10: true,
                    skip_game_intro: true,
                    disable_dof: true,
                    cache_dir: r"D:\Games\Portable Applications\Legend\High Performance SSD\Shader and Pipeline Cache\Long Storage Path\User Profile\cache".to_owned(),
                    ..LauncherConfig::default()
                };
                let mut app = LegendApp::for_layout_test(cfg, GraphicsSettings::default(), hw.clone());
                if banner {
                    app.settings_audit = SettingsIniAudit {
                        unknown_keys: vec![
                            "upscaler_sharpener".to_owned(),
                            "ray_reconstruction".to_owned(),
                            "weather_fix".to_owned(),
                            "crowd_density".to_owned(),
                            "traffic_density".to_owned(),
                            "film_grain".to_owned(),
                            "vignette".to_owned(),
                            "aim_vignette".to_owned(),
                            "draw_scale".to_owned(),
                            "depth_of_field".to_owned(),
                            "display_mode".to_owned(),
                        ],
                        untested_overrides: vec![
                            "people_texture_limit".to_owned(),
                            "deepsurface_quality".to_owned(),
                            "texture_level_bias".to_owned(),
                        ],
                        low_vram_risky_overrides: if hw.is_low_vram_gpu() {
                            vec![
                                "people_texture_limit".to_owned(),
                                "deepsurface_quality".to_owned(),
                                "texture_level_bias".to_owned(),
                            ]
                        } else {
                            Vec::new()
                        },
                    };
                    app.set_status("Cannot change cache folder: Choose a cache outside the game assets", true);
                    *app.update_state.lock().unwrap() = UpdateCheckState::UpdateAvailable(ReleaseInfo {
                        tag: "v9.9.9".to_owned(),
                        version: crate::updater::SemVer::parse("9.9.9").unwrap(),
                        html_url: REPO_URL.to_owned(),
                        notes: String::new(),
                        zip_asset: None,
                        checksum_asset: None,
                    });
                }
                for tab in [Tab::Play, Tab::Graphics, Tab::SystemCache, Tab::UpdatesCredits] {
                    let overflow = overflow_of(&mut app, tab);
                    if overflow > 0.5 {
                        failures.push(format!("{name} banner={banner} {tab:?}: {overflow:.1} pt"));
                    }
                }
            }
        }
        assert!(failures.is_empty(), "content clipped past the canvas:\n{}", failures.join("\n"));
    }
}
