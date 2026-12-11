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
    COMMUNITY_URL, CardBudget, ConsoleProfile, LEGEND_GIT_SHA, LEGEND_VERSION, LauncherConfig,
    REPO_URL, decode_png_rgba, version_badge,
};
use crate::launcher::{LaunchPlan, validate_game_exe_readonly};
use crate::settings_ini::{
    EXPOSURE_CHOICES, FRAME_GEN_CHOICES, FRAME_GENERATOR_CHOICES, FRAME_RATE_CHOICES,
    GraphicsSettings, HUD_PLACEMENT_CHOICES, HUD_SCALE_CHOICES, HardwarePreset,
    KEEP_PIPELINES_CHOICES, LANGUAGE_CHOICES, REFLEX_CHOICES, RESOLUTION_CHOICES,
    SHARPENING_CHOICES, SWITCH_CHOICES, SettingsIniFile, TEXTURE_DETAIL_CHOICES, UPSCALER_CHOICES,
    UPSCALER_MODE_CHOICES, apply_preset, is_valid_custom_resolution,
};
use crate::system_probe::{
    HardwareProbe, clear_cache_dir_safely, format_bytes, inspect_system, open_with_shell,
    run_zip_logs,
};
use crate::theme::{
    AMIGA_AMBER, BEVEL_HIGHLIGHT, BEVEL_SHADOW, C64_CYAN, CANVAS_BG, DESIGN_HEIGHT, DESIGN_WIDTH,
    INPUT_BORDER, LED_ERR, LED_OK, LED_WARN, LedStatus, PANEL_RAISED, PANEL_RECESSED, TEXT_MUTED,
    TEXT_PRIMARY, TEXT_SECONDARY, amber_cta_button, apply_workbench_style, callout_banner,
    combo_row, compute_responsive_scale, danger_button, led_pill, paint_copperbar, section_heading,
    segment_button, steel_button, tab_button, workbench_card, workbench_text_edit,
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
    show_update_notes: bool,

    zip_logs_running: Arc<AtomicBool>,
    zip_logs_result: Arc<Mutex<Option<Result<String, String>>>>,

    preview_intro_active: Arc<AtomicBool>,
    confirm_clear: Option<ConfirmClearKind>,
    last_monitor_key: Option<(i32, i32, i32)>,

    /// Set right before closing the egui window to hand off cleanly to `larp.exe`.
    pending_launch: Arc<Mutex<Option<LaunchPlan>>>,
}

impl LegendApp {
    pub fn new(
        cc: &eframe::CreationContext<'_>,
        pending_launch: Arc<Mutex<Option<LaunchPlan>>>,
        initial_zoom: f32,
    ) -> Self {
        apply_workbench_style(&cc.egui_ctx);
        cc.egui_ctx.set_zoom_factor(initial_zoom);

        let (cfg, cfg_path) = LauncherConfig::load();
        let ini_path = cfg.resolved_settings_ini();
        let ini = SettingsIniFile::load_or_default(&ini_path).unwrap_or_default();
        let gfx = GraphicsSettings::from_ini(&ini);
        let hw = inspect_system(&cfg, &gfx.pipeline_cache_dir);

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
            status_line: "Ready — game directory is strictly read-only.".to_owned(),
            status_is_error: false,
            banner_tex,
            icon_tex,
            update_state,
            install_state: Arc::new(Mutex::new(InstallState::Idle)),
            install_progress_bytes: Arc::new(AtomicU64::new(0)),
            show_update_notes: false,
            zip_logs_running: Arc::new(AtomicBool::new(false)),
            zip_logs_result: Arc::new(Mutex::new(None)),
            preview_intro_active: Arc::new(AtomicBool::new(false)),
            confirm_clear: None,
            last_monitor_key: None,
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
    }

    fn reload_ini_from_disk(&mut self) {
        self.ini_path = self.cfg.resolved_settings_ini();
        match SettingsIniFile::load_or_default(&self.ini_path) {
            Ok(ini) => {
                self.gfx = GraphicsSettings::from_ini(&ini);
                self.ini = ini;
                self.dirty_settings = false;
                self.refresh_probe();
                self.set_status(format!("Loaded {}", self.ini_path.display()), false);
            }
            Err(e) => {
                self.set_status(format!("Failed reading settings.ini: {e}"), true);
            }
        }
    }

    fn save_all(&mut self) -> bool {
        if self.gfx.use_custom_resolution && !is_valid_custom_resolution(&self.gfx.custom_resolution) {
            self.set_status(
                "Invalid custom resolution — use WxH format (e.g. 2560x1080).",
                true,
            );
            return false;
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
        self.set_status("Packaging diagnostic logs via larp zip-logs...", false);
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
        if !self.save_all() {
            return;
        }
        match LaunchPlan::build(&self.cfg, &self.gfx, false) {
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

    /// Keeps zoom factor and minimum window size synchronized with the active monitor's
    /// native resolution and DPI (including live drag across 1080p/1440p/4K monitors).
    fn sync_monitor_scale(&mut self, ctx: &egui::Context) {
        let Some(mon_pts) = ctx.input(|i| i.viewport().monitor_size) else {
            return;
        };
        let os_scale = ctx.native_pixels_per_point().unwrap_or(1.0).clamp(0.5, 4.0);
        let ppp = ctx.pixels_per_point().max(0.5);
        let phys_w = (mon_pts.x * ppp).round();
        let phys_h = (mon_pts.y * ppp).round();
        let key = (
            (phys_w / 16.0).round() as i32,
            (phys_h / 16.0).round() as i32,
            (os_scale * 100.0).round() as i32,
        );
        if self.last_monitor_key == Some(key) {
            return;
        }
        self.last_monitor_key = Some(key);

        let (zoom, _) = compute_responsive_scale(phys_w, phys_h, os_scale);
        ctx.set_zoom_factor(zoom);
        let target = Vec2::new(DESIGN_WIDTH, DESIGN_HEIGHT);
        ctx.send_viewport_cmd(egui::ViewportCommand::MinInnerSize(target));
        ctx.send_viewport_cmd(egui::ViewportCommand::InnerSize(target));
    }

    fn draw_header(&mut self, ui: &mut Ui, ctx: &egui::Context) {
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

        // Tab strip bar.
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

        // Non-blocking top Update Banner (ONLY shown when a newer GitHub release is found!).
        let available = self
            .update_state
            .lock()
            .ok()
            .and_then(|g| match &*g {
                UpdateCheckState::UpdateAvailable(info) => Some(info.clone()),
                _ => None,
            });
        if let Some(release) = available {
            egui::Frame::new()
                .fill(Color32::from_rgb(0x16, 0x26, 0x42))
                .inner_margin(Margin::symmetric(18, 8))
                .stroke(Stroke::new(1.0_f32, C64_CYAN))
                .show(ui, |ui| {
                    ui.horizontal(|ui| {
                        ui.label(
                            egui::RichText::new(format!("UPDATE AVAILABLE: {}", release.tag))
                                .size(12.5)
                                .strong()
                                .color(C64_CYAN),
                        );
                        ui.label(
                            egui::RichText::new(format!("(Installed: v{LEGEND_VERSION})"))
                                .size(12.0)
                                .color(TEXT_SECONDARY),
                        );
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            if release.zip_asset.is_some()
                                && release.checksum_asset.is_some()
                                && steel_button(ui, "Verified Update").clicked()
                            {
                                self.tab = Tab::UpdatesCredits;
                                self.trigger_verified_install(release.clone(), ctx.clone());
                            }
                            if steel_button(ui, "Open Release").clicked() {
                                open_with_shell(&release.html_url);
                            }
                            let toggle_lbl = if self.show_update_notes {
                                "Hide Notes"
                            } else {
                                "Release Notes"
                            };
                            if steel_button(ui, toggle_lbl).clicked() {
                                self.show_update_notes = !self.show_update_notes;
                            }
                        });
                    });
                    if self.show_update_notes && !release.notes.trim().is_empty() {
                        ui.add_space(6.0);
                        egui::ScrollArea::vertical().max_height(110.0).show(ui, |ui| {
                            ui.label(
                                egui::RichText::new(release.notes.trim())
                                    .size(11.5)
                                    .color(TEXT_PRIMARY),
                            );
                        });
                    }
                });
        }
    }

    fn draw_play_tab(&mut self, ui: &mut Ui, ctx: &egui::Context) {
        // 1. Live Hardware & Runtime Status LED Pill Strip.
        ui.horizontal_wrapped(|ui| {
            ui.spacing_mut().item_spacing = Vec2::new(8.0, 6.0);
            led_pill(
                ui,
                "GPU",
                &self.hw.short_gpu_label(),
                if self.hw.vram_bytes > 0 {
                    LedStatus::Ok
                } else {
                    LedStatus::Warn
                },
                Some(&self.hw.gpu_name),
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
                "larp.exe",
                if self.hw.larp_exe.is_some() {
                    "Ready"
                } else {
                    "Missing"
                },
                if self.hw.larp_exe.is_some() {
                    LedStatus::Ok
                } else {
                    LedStatus::Error
                },
                self.hw
                    .larp_exe
                    .as_ref()
                    .map(|p| p.to_string_lossy().into_owned())
                    .as_deref(),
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
                } else {
                    LedStatus::Warn
                },
                Some("D3D12\\D3D12Core.dll beside larp.exe (1.620 recommended)"),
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

        // 2. Title Executable Selector Card.
        workbench_card(ui, |ui| {
            section_heading(ui, "Title Executable (Read-Only)");
            ui.horizontal(|ui| {
                let edit = workbench_text_edit(
                    ui,
                    &mut self.cfg.game_exe,
                    r"Select game_scarlett_master.exe...",
                    (ui.available_width() - 120.0).max(200.0),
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

        // 3. Two-column body: Hardware-Aware Presets (2x2 grid, left) + Active Summary (right).
        ui.columns(2, |cols| {
            cols[0].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "One-Click Hardware-Aware Presets");
                    ui.label(
                        egui::RichText::new(
                            "Apply a clean baseline tuned for your GPU, VRAM, and RAM — writes real Legend settings.ini values.",
                        )
                        .size(11.5)
                        .color(TEXT_SECONDARY),
                    );
                    ui.add_space(8.0);
                    let mut chosen: Option<HardwarePreset> = None;
                    for pair in HardwarePreset::ALL.chunks(2) {
                        ui.columns(2, |tile_cols| {
                            for (idx, &preset) in pair.iter().enumerate() {
                                tile_cols[idx].vertical(|ui| {
                                    egui::Frame::new()
                                        .fill(PANEL_RAISED)
                                        .corner_radius(CornerRadius::same(4))
                                        .inner_margin(Margin::symmetric(10, 8))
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
                                                                .min_size(Vec2::new(54.0, 24.0)),
                                                            )
                                                            .clicked()
                                                        {
                                                            chosen = Some(preset);
                                                        }
                                                    },
                                                );
                                            });
                                            ui.add_space(3.0);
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
                        ui.add_space(6.0);
                    }
                    if let Some(preset) = chosen {
                        apply_preset(preset, &self.hw, &mut self.cfg, &mut self.gfx);
                        if self.save_all() {
                            self.set_status(format!("Preset applied: {}", preset.title()), false);
                        }
                    }
                });
            });

            cols[1].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "Active Configuration Summary");
                    egui::Grid::new("play_summary_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(16.0, 7.0))
                        .show(ui, |ui| {
                            summary_row(ui, "Console Profile", self.cfg.console.label());
                            summary_row(ui, "Output Resolution", self.gfx.effective_resolution());
                            summary_row(
                                ui,
                                "Upscaler",
                                &format!("{} ({})", self.gfx.upscaler, self.gfx.upscaler_mode),
                            );
                            summary_row(
                                ui,
                                "Frame Rate Cap",
                                if self.cfg.frame_rate_cap == "1000" {
                                    "Unlimited (1000)"
                                } else {
                                    &self.cfg.frame_rate_cap
                                },
                            );
                            summary_row(
                                ui,
                                "Frame Generation",
                                &format!("{} ({})", self.gfx.frame_generation, self.gfx.frame_generator),
                            );
                            summary_row(ui, "VRAM Budget", &self.cfg.card_budget.label());
                            summary_row(
                                ui,
                                "Cache Footprint",
                                &format!(
                                    "{} (Shaders: {}, Pipelines: {})",
                                    format_bytes(self.hw.cache.total_bytes()),
                                    format_bytes(self.hw.cache.shaders_bytes),
                                    format_bytes(self.hw.cache.pipelines_bytes),
                                ),
                            );
                            let launch_mode = if should_show_cold_intro(&self.hw.cache, false) {
                                "Cold Start -> 50-Hz C64 Intro (auto-closes)"
                            } else {
                                "Warm Cache -> Direct Launch (0 ms delay)"
                            };
                            summary_row(ui, "Startup Mode", launch_mode);
                        });

                    if self.gfx.has_series_s_native_warning(self.cfg.console) {
                        ui.add_space(8.0);
                        callout_banner(
                            ui,
                            LedStatus::Warn,
                            "Upscaler mode 'native' is paired with Series S. Consider 'quality' or 'balanced' to avoid VRAM exhaustion.",
                        );
                    }
                    if self.gfx.has_low_ram_pipeline_warning(self.hw.ram_gib()) {
                        ui.add_space(8.0);
                        callout_banner(
                            ui,
                            LedStatus::Warn,
                            "keep_graphics_pipelines is enabled on <= 16 GB RAM. Disable it in System & Cache to prevent commit exhaustion.",
                        );
                    }
                    if self.cfg.card_times_diag {
                        ui.add_space(8.0);
                        callout_banner(
                            ui,
                            LedStatus::Info,
                            "Diagnostics (LARP_CARD_TIMES) is enabled — reduces FPS while logging GPU pass timings.",
                        );
                    }
                });
            });
        });

        ui.add_space(12.0);

        // 4. Primary Action Bar.
        workbench_card(ui, |ui| {
            let can_launch = self.hw.larp_exe.is_some() && self.cfg.valid_game_exe().is_some();
            ui.horizontal(|ui| {
                let cta = amber_cta_button(ui, "LAUNCH LEGEND", can_launch);
                if cta.clicked() && can_launch {
                    self.handle_launch_click(ctx);
                }
                if !can_launch {
                    let reason = if self.hw.larp_exe.is_none() {
                        "larp.exe not found beside launcher — click 'Locate larp.exe...' to select it"
                    } else {
                        "Select game_scarlett_master.exe above to enable launch"
                    };
                    cta.on_hover_text(reason);
                }

                if self.hw.larp_exe.is_none() {
                    ui.add_space(6.0);
                    if steel_button(ui, "Locate larp.exe...").clicked()
                        && let Some(path) = rfd::FileDialog::new()
                            .set_title("Locate Legend Runtime (larp.exe)")
                            .add_filter("Legend Runtime", &["exe"])
                            .pick_file()
                    {
                        self.cfg.larp_exe = path.to_string_lossy().into_owned();
                        let _ = self.cfg.save(&self.cfg_path);
                        self.refresh_probe();
                        if self.hw.larp_exe.is_some() {
                            self.set_status(
                                format!("Runtime linked: {}", path.display()),
                                false,
                            );
                        } else {
                            self.set_status("Selected larp.exe path is not accessible.", true);
                        }
                    }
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
                        .spacing(Vec2::new(16.0, 8.0))
                        .show(ui, |ui| {
                            ui.label(
                                egui::RichText::new("Console Profile")
                                    .size(12.5)
                                    .strong()
                                    .color(TEXT_PRIMARY),
                            )
                            .on_hover_text("Passed via --console (Series S lowers VRAM targets)");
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
                            ui.end_row();

                            ui.label(
                                egui::RichText::new("Output Resolution")
                                    .size(12.5)
                                    .strong()
                                    .color(TEXT_PRIMARY),
                            )
                            .on_hover_text("settings.ini [picture] resolution (takes effect on start)");
                            ui.horizontal(|ui| {
                                let current_label = if self.gfx.use_custom_resolution {
                                    "Custom (WxH)"
                                } else {
                                    RESOLUTION_CHOICES
                                        .iter()
                                        .find(|(k, _)| k.eq_ignore_ascii_case(&self.gfx.resolution))
                                        .map_or(self.gfx.resolution.as_str(), |(_, l)| *l)
                                };
                                egui::ComboBox::from_id_salt("gfx_resolution")
                                    .selected_text(egui::RichText::new(current_label).color(TEXT_PRIMARY))
                                    .width(255.0)
                                    .show_ui(ui, |ui| {
                                        for &(val, lbl) in RESOLUTION_CHOICES {
                                            let sel = !self.gfx.use_custom_resolution
                                                && self.gfx.resolution.eq_ignore_ascii_case(val);
                                            if ui.selectable_label(sel, lbl).clicked() {
                                                self.gfx.use_custom_resolution = false;
                                                self.gfx.resolution = val.to_owned();
                                                changed = true;
                                            }
                                        }
                                        if ui
                                            .selectable_label(self.gfx.use_custom_resolution, "Custom (WxH)...")
                                            .clicked()
                                        {
                                            self.gfx.use_custom_resolution = true;
                                            if self.gfx.custom_resolution.is_empty() {
                                                self.gfx.custom_resolution = "2560x1440".to_owned();
                                            }
                                            changed = true;
                                        }
                                    });
                                if self.gfx.use_custom_resolution {
                                    let resp = workbench_text_edit(
                                        ui,
                                        &mut self.gfx.custom_resolution,
                                        "2560x1440",
                                        96.0,
                                    );
                                    if resp.changed() {
                                        changed = true;
                                    }
                                }
                            });
                            ui.end_row();

                            changed |= combo_row(
                                ui,
                                "gfx_upscaler",
                                "Upscaler",
                                "DLSS, AMD FSR (4/3.1), DittoSR, or title built-in",
                                &mut self.gfx.upscaler,
                                UPSCALER_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_upscaler_mode",
                                "Upscaler Mode",
                                "Internal render scale ratio while upscaling",
                                &mut self.gfx.upscaler_mode,
                                UPSCALER_MODE_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_sharpening",
                                "Upscaler Sharpening",
                                "FSR RCAS / NVIDIA Image Scaling sharpness",
                                &mut self.gfx.upscaler_sharpening,
                                SHARPENING_CHOICES,
                            );
                        });

                    if self.gfx.has_series_s_native_warning(self.cfg.console) {
                        ui.add_space(6.0);
                        callout_banner(
                            ui,
                            LedStatus::Warn,
                            "Native mode + Series S increases internal targets and may cause VRAM/device-lost errors on 8 GB GPUs. Prefer Quality or Balanced.",
                        );
                    }
                    if self.gfx.has_nonstandard_resolution_note() {
                        ui.add_space(6.0);
                        callout_banner(
                            ui,
                            LedStatus::Info,
                            "Custom value outside built-in larp table (720p, 1080p, 1440p, 3440x1440, 4K) may be ignored.",
                        );
                    }
                });

                ui.add_space(10.0);

                workbench_card(ui, |ui| {
                    section_heading(ui, "Frame Pacing, Reflex & Frame Generation");
                    egui::Grid::new("gfx_pacing_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(16.0, 8.0))
                        .show(ui, |ui| {
                            changed |= combo_row(
                                ui,
                                "gfx_fps_cap",
                                "Frame Rate Cap",
                                "Passed cleanly via LARP_FRAME_RATE (supports up to 1000)",
                                &mut self.cfg.frame_rate_cap,
                                FRAME_RATE_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_reflex",
                                "NVIDIA Reflex",
                                "Reduces render queue latency (NVIDIA GPUs)",
                                &mut self.gfx.reflex,
                                REFLEX_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_fg",
                                "Frame Generation",
                                "Generated intermediate frames (requires an active upscaler)",
                                &mut self.gfx.frame_generation,
                                FRAME_GEN_CHOICES,
                            );
                            changed |= combo_row(
                                ui,
                                "gfx_fg_gen",
                                "Frame Generator Backend",
                                "DLSS FG, FSR FG, MVFG (any GPU), or DittoSR",
                                &mut self.gfx.frame_generator,
                                FRAME_GENERATOR_CHOICES,
                            );
                        });
                });
            });

            // Right column: Quality, Camera, HUD & Language + Detected Upscaler DLLs
            cols[1].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "Quality, Camera, HUD & Language");
                    egui::Grid::new("gfx_visuals_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(16.0, 8.0))
                        .show(ui, |ui| {
                            changed |= combo_row(
                                ui,
                                "gfx_tex_detail",
                                "Texture Detail",
                                "Mip drop level for streamed textures (saves VRAM)",
                                &mut self.gfx.texture_detail,
                                TEXTURE_DETAIL_CHOICES,
                            );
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
                        });
                    ui.add_space(6.0);
                    ui.label(
                        egui::RichText::new("Tip: Hover any label or dropdown for technical details.")
                            .size(11.0)
                            .color(TEXT_MUTED),
                    );
                });

                ui.add_space(10.0);

                workbench_card(ui, |ui| {
                    section_heading(ui, "Detected Upscaler & Frame-Gen Libraries");
                    ui.horizontal_wrapped(|ui| {
                        led_pill(
                            ui,
                            "nvngx_dlss.dll",
                            if self.hw.dlss_present { "Found" } else { "Not Found" },
                            if self.hw.dlss_present { LedStatus::Ok } else { LedStatus::Warn },
                            None,
                        );
                        led_pill(
                            ui,
                            "nvngx_dlssg.dll",
                            if self.hw.dlss_fg_present { "Found" } else { "Not Found" },
                            if self.hw.dlss_fg_present { LedStatus::Ok } else { LedStatus::Warn },
                            None,
                        );
                        led_pill(
                            ui,
                            "FSR Loader",
                            if self.hw.fsr_present { "Found" } else { "Not Found" },
                            if self.hw.fsr_present { LedStatus::Ok } else { LedStatus::Warn },
                            None,
                        );
                    });
                });
            });
        });

        ui.add_space(10.0);

        // Save / Reload footer for Graphics tab.
        workbench_card(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label(
                    egui::RichText::new(format!("Target: {}", self.ini_path.display()))
                        .size(11.5)
                        .color(TEXT_SECONDARY),
                );
                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if steel_button(ui, "Save settings.ini").clicked() {
                        self.save_all();
                    }
                    if steel_button(ui, "Reload Disk").clicked() {
                        self.reload_ini_from_disk();
                    }
                    if steel_button(ui, "Reset Defaults").clicked() {
                        let pdir = self.gfx.pipeline_cache_dir.clone();
                        let keep = self.gfx.keep_graphics_pipelines.clone();
                        self.gfx = GraphicsSettings::default();
                        self.gfx.pipeline_cache_dir = pdir;
                        self.gfx.keep_graphics_pipelines = keep;
                        self.cfg.frame_rate_cap = "default".to_owned();
                        self.dirty_settings = true;
                        self.save_all();
                        self.set_status("Graphics reset to defaults and saved.", false);
                    }
                });
            });
        });

        if changed {
            self.dirty_settings = true;
            if !self.gfx.use_custom_resolution || is_valid_custom_resolution(&self.gfx.custom_resolution) {
                self.save_all();
            }
        }
    }

    fn draw_system_cache_tab(&mut self, ui: &mut Ui, ctx: &egui::Context) {
        let mut path_changed = false;
        let mut option_changed = false;

        ui.columns(2, |cols| {
            // Left column: Runtime & Storage Paths (clean stacked 2-line rows so paths never wrap/squish)
            cols[0].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "Runtime & Storage Paths");
                    path_changed |= path_picker_row(
                        ui,
                        "larp.exe",
                        "Auto-detected beside launcher if blank",
                        &mut self.cfg.larp_exe,
                        true,
                    );
                    path_changed |= path_picker_row(
                        ui,
                        "LARP_DATA_DIR",
                        &format!("Resolved: {}", self.cfg.resolved_data_dir().display()),
                        &mut self.cfg.data_dir,
                        false,
                    );
                    path_changed |= path_picker_row(
                        ui,
                        "LARP_CACHE_DIR",
                        &format!("Resolved: {}", self.cfg.resolved_cache_dir().display()),
                        &mut self.cfg.cache_dir,
                        false,
                    );
                    path_changed |= path_picker_row(
                        ui,
                        "LARP_DLSS_PATH",
                        "Folder with nvngx_dlss.dll / nvngx_dlssg.dll",
                        &mut self.cfg.dlss_path,
                        false,
                    );
                    option_changed |= path_picker_row(
                        ui,
                        "pipeline_cache_dir",
                        "settings.ini [layer] override ('default' = cache/pipelines)",
                        &mut self.gfx.pipeline_cache_dir,
                        false,
                    );
                    ui.add_space(4.0);
                    ui.horizontal(|ui| {
                        if steel_button(ui, "Save Paths & Reload").clicked() {
                            let new_ini = self.cfg.resolved_settings_ini();
                            let switched_to_existing = new_ini != self.ini_path && new_ini.is_file();
                            if switched_to_existing {
                                // Preserve an existing settings.ini in the newly chosen LARP_DATA_DIR
                                // instead of overwriting it with stale in-memory values.
                                if let Err(e) = self.cfg.save(&self.cfg_path) {
                                    self.set_status(format!("Could not save launcher config: {e}"), true);
                                } else {
                                    self.reload_ini_from_disk();
                                }
                            } else if self.save_all() {
                                self.reload_ini_from_disk();
                            }
                        }
                        if steel_button(ui, "Open Logs Dir").clicked() {
                            let logs = self.cfg.resolved_logs_dir();
                            let _ = std::fs::create_dir_all(&logs);
                            open_with_shell(&logs.to_string_lossy());
                        }
                    });
                });
            });

            // Right column: Memory Budget & Diagnostics + Cache Inspector
            cols[1].vertical(|ui| {
                workbench_card(ui, |ui| {
                    section_heading(ui, "Memory Budget, Residency & Diagnostics");
                    egui::Grid::new("sys_mem_grid")
                        .num_columns(2)
                        .spacing(Vec2::new(16.0, 8.0))
                        .show(ui, |ui| {
                            ui.label(
                                egui::RichText::new("VRAM Budget (--card-budget)")
                                    .size(12.5)
                                    .strong()
                                    .color(TEXT_PRIMARY),
                            )
                            .on_hover_text("Caps GPU memory reported to Legend; Auto follows driver budget");
                            egui::ComboBox::from_id_salt("sys_vram_budget")
                                .selected_text(
                                    egui::RichText::new(self.cfg.card_budget.label()).color(TEXT_PRIMARY),
                                )
                                .width(255.0)
                                .show_ui(ui, |ui| {
                                    for preset in CardBudget::PRESETS {
                                        if ui
                                            .selectable_label(self.cfg.card_budget == preset, preset.label())
                                            .clicked()
                                        {
                                            self.cfg.card_budget = preset;
                                            option_changed = true;
                                        }
                                    }
                                });
                            ui.end_row();

                            option_changed |= combo_row(
                                ui,
                                "sys_keep_psos",
                                "keep_graphics_pipelines",
                                "Keep warmed PSOs resident in RAM (64 GB+ RAM systems only)",
                                &mut self.gfx.keep_graphics_pipelines,
                                KEEP_PIPELINES_CHOICES,
                            );

                            ui.label(
                                egui::RichText::new("GPU Timing (LARP_CARD_TIMES)")
                                    .size(12.5)
                                    .strong()
                                    .color(TEXT_PRIMARY),
                            )
                            .on_hover_text("Off by default — enabling GPU timestamp queries reduces FPS");
                            if ui
                                .checkbox(
                                    &mut self.cfg.card_times_diag,
                                    egui::RichText::new("Enable LARP_CARD_TIMES=1").color(TEXT_PRIMARY),
                                )
                                .changed()
                            {
                                option_changed = true;
                            }
                            ui.end_row();
                        });

                    if self.hw.ram_gib() > 0.0 && self.hw.ram_gib() <= 16.5 {
                        ui.add_space(6.0);
                        let sev = if self.gfx.has_low_ram_pipeline_warning(self.hw.ram_gib()) {
                            LedStatus::Error
                        } else {
                            LedStatus::Warn
                        };
                        callout_banner(
                            ui,
                            sev,
                            &format!(
                                "Detected {:.1} GiB RAM: keep `keep_graphics_pipelines` set to `default`/`off` to avoid commit exhaustion.",
                                self.hw.ram_gib()
                            ),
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
                        let zip_enabled = !zip_busy && self.hw.larp_exe.is_some();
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
                        if !zip_enabled && !zip_busy {
                            zip_btn.clone().on_disabled_hover_text("Set larp.exe path to enable log packaging");
                        }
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

        if path_changed {
            self.dirty_settings = true;
            let _ = self.cfg.save(&self.cfg_path);
            self.refresh_probe();
        }
        if option_changed {
            self.dirty_settings = true;
            self.save_all();
        }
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

impl eframe::App for LegendApp {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        self.sync_monitor_scale(ctx);
        self.poll_background_results();

        egui::TopBottomPanel::top("legend_top_header")
            .frame(egui::Frame::new().fill(CANVAS_BG).inner_margin(Margin::ZERO))
            .show(ctx, |ui| {
                self.draw_header(ui, ctx);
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

        egui::CentralPanel::default()
            .frame(
                egui::Frame::new()
                    .fill(CANVAS_BG)
                    .inner_margin(Margin::symmetric(18, 12)),
            )
            .show(ctx, |ui| match self.tab {
                Tab::Play => self.draw_play_tab(ui, ctx),
                Tab::Graphics => self.draw_graphics_tab(ui),
                Tab::SystemCache => self.draw_system_cache_tab(ui, ctx),
                Tab::UpdatesCredits => self.draw_updates_credits_tab(ui, ctx),
            });

        self.draw_confirm_clear_modal(ctx);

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

fn path_picker_row(
    ui: &mut Ui,
    label: &str,
    hint: &str,
    value: &mut String,
    pick_exe: bool,
) -> bool {
    let mut changed = false;
    ui.horizontal(|ui| {
        ui.label(egui::RichText::new(label).size(12.5).strong().color(TEXT_PRIMARY));
        ui.add_space(6.0);
        ui.add(
            egui::Label::new(egui::RichText::new(hint).size(11.0).color(TEXT_MUTED)).truncate(),
        )
        .on_hover_text(hint);
    });
    ui.add_space(2.0);
    ui.horizontal(|ui| {
        let input_w = (ui.available_width() - 96.0).max(180.0);
        let edit = workbench_text_edit(ui, value, "(auto)", input_w);
        if edit.changed() {
            changed = true;
        }
        if steel_button(ui, "Browse...").clicked() {
            let picked = if pick_exe {
                rfd::FileDialog::new()
                    .set_title(format!("Select {label}"))
                    .add_filter("Executable", &["exe"])
                    .pick_file()
            } else {
                rfd::FileDialog::new()
                    .set_title(format!("Select {label} Folder"))
                    .pick_folder()
            };
            if let Some(p) = picked {
                *value = p.to_string_lossy().into_owned();
                changed = true;
            }
        }
    });
    ui.add_space(5.0);
    changed
}

fn load_texture(ctx: &egui::Context, name: &str, png_bytes: &[u8]) -> Option<TextureHandle> {
    let (w, h, rgba) = decode_png_rgba(png_bytes).ok()?;
    let image = ColorImage::from_rgba_unmultiplied([w as usize, h as usize], &rgba);
    Some(ctx.load_texture(name, image, TextureOptions::LINEAR))
}
