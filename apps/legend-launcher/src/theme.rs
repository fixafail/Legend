// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Modern Obsidian Dark & Legend Orange visual theme for the Legend Launcher.
//!
//! Calm high-contrast dark surfaces (`#0C0D10` / `#14161B`) paired with vibrant
//! Legend Orange (`#F97316`) primary actions, crisp hairline borders, and
//! zero-scrollbar responsive scaling across 768p through 4K monitors.

use egui::epaint::{Mesh, Shape};
use egui::{Color32, CornerRadius, Margin, Pos2, Rect, Sense, Stroke, StrokeKind, Ui, Vec2, Visuals};

/// Logical design canvas dimensions (in egui points) where every page fits
/// cleanly with zero vertical or horizontal scrollbars.
pub const DESIGN_WIDTH: f32 = 1280.0;
pub const DESIGN_HEIGHT: f32 = 820.0;

/// Fixed width of the left navigation sidebar (in egui points).
pub const SIDEBAR_WIDTH: f32 = 216.0;

/// Computes the responsive `(egui_zoom_factor, [logical_w, logical_h])` for a
/// monitor's physical resolution `(phys_w, phys_h)` and OS DPI scale `os_scale`.
pub fn compute_responsive_scale(
    monitor_phys_w: f32,
    monitor_phys_h: f32,
    os_scale: f32,
) -> (f32, [f32; 2]) {
    let os = os_scale.clamp(0.5, 4.0);
    let phys_w = monitor_phys_w.max(800.0);
    let phys_h = monitor_phys_h.max(600.0);

    // Reserve room for Windows taskbar and title bar chrome.
    let usable_w = (phys_w * 0.94).max(640.0);
    let usable_h = ((phys_h - 60.0) * 0.92).max(480.0);

    // Desired physical footprint (~68% width, ~77% height of usable screen).
    let desired_phys_scale =
        ((phys_w * 0.68) / DESIGN_WIDTH).min((usable_h * 0.84) / DESIGN_HEIGHT);
    let max_fit_scale = (usable_w / DESIGN_WIDTH).min(usable_h / DESIGN_HEIGHT);

    let effective_scale = desired_phys_scale
        .max(os)
        .clamp(0.75, 2.50)
        .min(max_fit_scale.max(0.65));

    let zoom = (effective_scale / os).clamp(0.60, 2.50);
    let logical_w = (DESIGN_WIDTH * zoom).round();
    let logical_h = (DESIGN_HEIGHT * zoom).round();
    (zoom, [logical_w, logical_h])
}

/// Computes a crisp, aspect-preserving display size for the native 768x544 C64
/// intro window so it scales up cleanly on 1440p (1.5x) and 4K (2x) displays.
pub fn compute_c64_intro_size(screen_w: i32, screen_h: i32) -> (i32, i32) {
    let sw = screen_w.max(800) as f32;
    let sh = screen_h.max(600) as f32;
    let max_fit = ((sw * 0.80) / 768.0).min((sh * 0.80) / 544.0);
    let scale = if max_fit >= 2.0 && sh >= 1900.0 {
        2.0
    } else if max_fit >= 1.5 && sh >= 1300.0 {
        1.5
    } else {
        max_fit.min(1.0).max(0.75)
    };
    ((768.0 * scale).round() as i32, (544.0 * scale).round() as i32)
}

/// Deep Vice-night main canvas (`#0B0C14`).
pub const CANVAS_BG: Color32 = Color32::from_rgb(0x0B, 0x0C, 0x14);
/// Left navigation rail (`#0E101B`).
pub const SIDEBAR_BG: Color32 = Color32::from_rgb(0x0E, 0x10, 0x1B);
/// Persistent bottom action bar (`#0D0F19`).
pub const BOTTOM_BAR_BG: Color32 = Color32::from_rgb(0x0D, 0x0F, 0x19);
/// Primary card surface (`#141725`).
pub const PANEL_RECESSED: Color32 = Color32::from_rgb(0x14, 0x17, 0x25);
/// Elevated interactive surface (`#1B1F30`).
pub const PANEL_RAISED: Color32 = Color32::from_rgb(0x1B, 0x1F, 0x30);
/// Interactive hover surface (`#242A3E`).
pub const PANEL_HOVER: Color32 = Color32::from_rgb(0x24, 0x2A, 0x3E);
/// Crisp subtle card border (`#23283A`).
pub const BEVEL_HIGHLIGHT: Color32 = Color32::from_rgb(0x23, 0x28, 0x3A);

/// Vibrant Legend Orange primary accent (`#FF7A1A`), start of the sunset gradient.
pub const AMIGA_AMBER: Color32 = Color32::from_rgb(0xFF, 0x7A, 0x1A);
/// Legend Orange hover highlight (`#FF9040`).
pub const AMIGA_AMBER_HOVER: Color32 = Color32::from_rgb(0xFF, 0x90, 0x40);
/// Legend Orange pressed shade (`#E0620C`).
pub const LEGEND_ORANGE_PRESSED: Color32 = Color32::from_rgb(0xE0, 0x62, 0x0C);
/// Vice sunset pink (`#FF3D7F`), end of the sunset gradient.
pub const SUNSET_PINK: Color32 = Color32::from_rgb(0xFF, 0x3D, 0x7F);
/// Soft warm wash for active presets / callouts (`#2A1822`).
pub const LEGEND_ORANGE_SOFT: Color32 = Color32::from_rgb(0x2A, 0x18, 0x22);
/// Crisp informational sky accent (`#4CC9F0`).
pub const C64_CYAN: Color32 = Color32::from_rgb(0x4C, 0xC9, 0xF0);
/// Fluxer community brand indigo (`#5865F2`).
pub const FLUXER_INDIGO: Color32 = Color32::from_rgb(0x58, 0x65, 0xF2);
pub const FLUXER_INDIGO_HOVER: Color32 = Color32::from_rgb(0x6C, 0x78, 0xF8);

/// Healthy emerald LED (`#22C55E`).
pub const LED_OK: Color32 = Color32::from_rgb(0x22, 0xC5, 0x5E);
/// Warning warm amber LED (`#F59E0B`).
pub const LED_WARN: Color32 = Color32::from_rgb(0xF5, 0x9E, 0x0B);
/// Error coral red LED (`#EF4444`).
pub const LED_ERR: Color32 = Color32::from_rgb(0xEF, 0x44, 0x44);

/// Deep recessed input well (`#0A0B12`) for TextEdit fields.
pub const INPUT_BG: Color32 = Color32::from_rgb(0x0A, 0x0B, 0x12);
/// Crisp border for inactive inputs and dropdowns (`#30364C`).
pub const INPUT_BORDER: Color32 = Color32::from_rgb(0x30, 0x36, 0x4C);

pub const TEXT_PRIMARY: Color32 = Color32::from_rgb(0xF2, 0xF3, 0xFA);
pub const TEXT_SECONDARY: Color32 = Color32::from_rgb(0xA6, 0xAD, 0xC4);
pub const TEXT_MUTED: Color32 = Color32::from_rgb(0x70, 0x78, 0x94);
pub const TEXT_DARK: Color32 = Color32::from_rgb(0x12, 0x0A, 0x10);

fn lerp_color(a: Color32, b: Color32, t: f32) -> Color32 {
    let mix = |x: u8, y: u8| (f32::from(x) + (f32::from(y) - f32::from(x)) * t).round() as u8;
    Color32::from_rgba_premultiplied(mix(a.r(), b.r()), mix(a.g(), b.g()), mix(a.b(), b.b()), mix(a.a(), b.a()))
}

/// Fills `rect` (rounded by `radius`) with a left-to-right gradient.
pub fn gradient_round_rect(painter: &egui::Painter, rect: Rect, radius: f32, left: Color32, right: Color32) {
    let r = radius.min(rect.height() * 0.5).min(rect.width() * 0.5).max(0.0);
    let steps = 48u32;
    let mut mesh = Mesh::default();
    for i in 0..=steps {
        let t = i as f32 / steps as f32;
        let x = rect.left() + rect.width() * t;
        let dx = if x < rect.left() + r {
            rect.left() + r - x
        } else if x > rect.right() - r {
            x - (rect.right() - r)
        } else {
            0.0
        };
        let inset = if dx > 0.0 { r - (r * r - dx * dx).max(0.0).sqrt() } else { 0.0 };
        let c = lerp_color(left, right, t);
        mesh.colored_vertex(Pos2::new(x, rect.top() + inset), c);
        mesh.colored_vertex(Pos2::new(x, rect.bottom() - inset), c);
        if i > 0 {
            let b = i * 2;
            mesh.add_triangle(b - 2, b - 1, b);
            mesh.add_triangle(b - 1, b + 1, b);
        }
    }
    painter.add(Shape::mesh(mesh));
}

/// Legend's signature: a thin Vice-sunset line (orange to pink).
pub fn paint_sunset_line(painter: &egui::Painter, rect: Rect) {
    gradient_round_rect(painter, rect, rect.height() * 0.5, AMIGA_AMBER, SUNSET_PINK);
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum LedStatus {
    Ok,
    Warn,
    Error,
    Info,
}

impl LedStatus {
    pub const fn color(self) -> Color32 {
        match self {
            Self::Ok => LED_OK,
            Self::Warn => LED_WARN,
            Self::Error => LED_ERR,
            Self::Info => C64_CYAN,
        }
    }
}

/// Loads Windows `Segoe UI` (when available) as the primary proportional font
/// while keeping egui's bundled fonts as fallbacks for symbols and icons.
#[cfg(windows)]
pub fn install_system_fonts(ctx: &egui::Context) {
    // Segoe UI for text, Segoe UI Symbol right behind it for ✓ ▶ ◆ ▣ ◉ and
    // friends; egui's bundled fonts stay as the last fallback.
    let mut fonts = egui::FontDefinitions::default();
    let mut slot = 0usize;
    for (name, path) in [
        ("windows_ui", r"C:\Windows\Fonts\segoeui.ttf"),
        ("windows_symbols", r"C:\Windows\Fonts\seguisym.ttf"),
    ] {
        if let Ok(bytes) = std::fs::read(path) {
            fonts
                .font_data
                .insert(name.to_owned(), std::sync::Arc::new(egui::FontData::from_owned(bytes)));
            fonts
                .families
                .entry(egui::FontFamily::Proportional)
                .or_default()
                .insert(slot, name.to_owned());
            slot += 1;
        }
    }
    if slot > 0 {
        ctx.set_fonts(fonts);
    }
}

#[cfg(not(windows))]
pub fn install_system_fonts(_ctx: &egui::Context) {}

/// Applies the Obsidian Dark & Legend Orange theme to the egui context.
///
/// Forces Dark theme preference AND installs identical visuals for both
/// `Theme::Dark` and `Theme::Light` so Windows Light Mode can never revert
/// inputs or popups to white `Visuals::light()`.
pub fn apply_workbench_style(ctx: &egui::Context) {
    ctx.set_theme(egui::ThemePreference::Dark);

    let mut style = (*ctx.style_of(egui::Theme::Dark)).clone();
    style.spacing.item_spacing = Vec2::new(10.0, 8.0);
    style.spacing.button_padding = Vec2::new(12.0, 6.0);
    style.spacing.combo_width = COMBO_WIDTH;
    style.spacing.scroll.bar_width = 7.0;

    let mut visuals = Visuals::dark();
    visuals.dark_mode = true;
    visuals.panel_fill = CANVAS_BG;
    visuals.window_fill = PANEL_RECESSED;
    visuals.extreme_bg_color = INPUT_BG;
    visuals.faint_bg_color = PANEL_RECESSED;
    visuals.code_bg_color = Color32::from_rgb(0x11, 0x13, 0x18);
    visuals.override_text_color = Some(TEXT_PRIMARY);
    visuals.selection.bg_fill = Color32::from_rgba_unmultiplied(0xF9, 0x73, 0x16, 0x58);
    visuals.selection.stroke = Stroke::new(1.0_f32, AMIGA_AMBER);
    visuals.text_cursor.stroke = Stroke::new(2.0_f32, AMIGA_AMBER);

    visuals.widgets.noninteractive.bg_fill = PANEL_RECESSED;
    visuals.widgets.noninteractive.weak_bg_fill = PANEL_RECESSED;
    visuals.widgets.noninteractive.bg_stroke = Stroke::new(1.0_f32, BEVEL_HIGHLIGHT);
    visuals.widgets.noninteractive.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    visuals.widgets.noninteractive.corner_radius = CornerRadius::same(6);

    visuals.widgets.inactive.bg_fill = PANEL_RAISED;
    visuals.widgets.inactive.weak_bg_fill = PANEL_RAISED;
    visuals.widgets.inactive.bg_stroke = Stroke::new(1.0_f32, INPUT_BORDER);
    visuals.widgets.inactive.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    visuals.widgets.inactive.corner_radius = CornerRadius::same(6);

    visuals.widgets.hovered.bg_fill = PANEL_HOVER;
    visuals.widgets.hovered.weak_bg_fill = PANEL_HOVER;
    visuals.widgets.hovered.bg_stroke = Stroke::new(1.1_f32, AMIGA_AMBER);
    visuals.widgets.hovered.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    visuals.widgets.hovered.corner_radius = CornerRadius::same(6);

    visuals.widgets.active.bg_fill = Color32::from_rgb(0x2F, 0x22, 0x18);
    visuals.widgets.active.weak_bg_fill = Color32::from_rgb(0x2F, 0x22, 0x18);
    visuals.widgets.active.bg_stroke = Stroke::new(1.4_f32, AMIGA_AMBER);
    visuals.widgets.active.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    visuals.widgets.active.corner_radius = CornerRadius::same(6);

    visuals.widgets.open.bg_fill = PANEL_HOVER;
    visuals.widgets.open.weak_bg_fill = PANEL_HOVER;
    visuals.widgets.open.bg_stroke = Stroke::new(1.2_f32, AMIGA_AMBER);
    visuals.widgets.open.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    visuals.widgets.open.corner_radius = CornerRadius::same(6);

    visuals.window_stroke = Stroke::new(1.0_f32, INPUT_BORDER);
    visuals.window_corner_radius = CornerRadius::same(10);

    style.visuals = visuals;
    ctx.set_style_of(egui::Theme::Dark, style.clone());
    ctx.set_style_of(egui::Theme::Light, style);
}

/// Renders a sleek Obsidian card container with subtle hairline border.
pub fn workbench_card<R>(ui: &mut Ui, add_contents: impl FnOnce(&mut Ui) -> R) -> R {
    egui::Frame::new()
        .fill(PANEL_RECESSED)
        .corner_radius(CornerRadius::same(8))
        .inner_margin(Margin::symmetric(14, 11))
        .stroke(Stroke::new(1.0_f32, BEVEL_HIGHLIGHT))
        .show(ui, add_contents)
        .inner
}

/// Draws a calm page title + muted 1-line subtitle at the top of a central view.
pub fn page_header(ui: &mut Ui, title: &str, subtitle: &str) {
    ui.label(
        egui::RichText::new(title)
            .size(21.0)
            .strong()
            .color(TEXT_PRIMARY),
    );
    ui.add_space(1.0);
    ui.label(
        egui::RichText::new(subtitle)
            .size(12.0)
            .color(TEXT_SECONDARY),
    );
    ui.add_space(10.0);
}

/// Draws a restrained uppercase Legend Orange section heading with a subtle divider.
pub fn section_heading(ui: &mut Ui, title: &str) {
    ui.horizontal(|ui| {
        ui.label(
            egui::RichText::new(title.to_uppercase())
                .size(11.0)
                .strong()
                .color(AMIGA_AMBER),
        );
    });
    let width = ui.available_width();
    let (rect, _) = ui.allocate_exact_size(Vec2::new(width, 4.0), Sense::hover());
    ui.painter().line_segment(
        [Pos2::new(rect.left(), rect.center().y), Pos2::new(rect.right(), rect.center().y)],
        Stroke::new(1.0_f32, BEVEL_HIGHLIGHT),
    );
    ui.add_space(4.0);
}

/// Renders a clean vertical sidebar navigation item with optional orange badge count.
pub fn sidebar_nav_item(
    ui: &mut Ui,
    icon: &str,
    label: &str,
    active: bool,
    badge: Option<usize>,
) -> egui::Response {
    let desired = Vec2::new(ui.available_width(), 36.0);
    let (rect, response) = ui.allocate_exact_size(desired, Sense::click());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        if active {
            // Soft Vice-sunset shimmer instead of a hard accent strip.
            gradient_round_rect(
                p,
                rect,
                9.0,
                Color32::from_rgba_unmultiplied(0xFF, 0x7A, 0x1A, 0x30),
                Color32::from_rgba_unmultiplied(0xFF, 0x3D, 0x7F, 0x0A),
            );
            p.rect_stroke(
                rect,
                CornerRadius::same(9),
                Stroke::new(1.0_f32, Color32::from_rgba_unmultiplied(0xFF, 0x7A, 0x1A, 0x40)),
                StrokeKind::Inside,
            );
        } else if response.hovered() {
            p.rect_filled(rect, CornerRadius::same(9), Color32::from_rgb(0x16, 0x19, 0x28));
        }

        let icon_color = if active { AMIGA_AMBER } else { TEXT_MUTED };
        p.text(
            Pos2::new(rect.left() + 20.0, rect.center().y),
            egui::Align2::CENTER_CENTER,
            icon,
            egui::FontId::proportional(13.0),
            icon_color,
        );

        let text_color = if active || response.hovered() {
            TEXT_PRIMARY
        } else {
            TEXT_SECONDARY
        };
        p.text(
            Pos2::new(rect.left() + 34.0, rect.center().y),
            egui::Align2::LEFT_CENTER,
            label,
            egui::FontId::proportional(13.0),
            text_color,
        );

        if let Some(count) = badge.filter(|&c| c > 0) {
            let txt = count.to_string();
            let center = Pos2::new(rect.right() - 18.0, rect.center().y);
            let pill = Rect::from_center_size(center, Vec2::new(20.0, 18.0));
            p.rect_filled(pill, CornerRadius::same(9), AMIGA_AMBER);
            p.text(
                center,
                egui::Align2::CENTER_CENTER,
                txt,
                egui::FontId::proportional(11.0),
                TEXT_DARK,
            );
        }
    }
    response.on_hover_cursor(egui::CursorIcon::PointingHand)
}

/// Renders a compact circular `?` help icon button that turns orange on hover.
pub fn help_icon_button(ui: &mut Ui, active: bool, tooltip: &str) -> egui::Response {
    let (rect, response) = ui.allocate_exact_size(Vec2::splat(22.0), Sense::click());
    if ui.is_rect_visible(rect) {
        let hovered = response.hovered();
        let (fill, stroke, fg) = if active {
            (AMIGA_AMBER, AMIGA_AMBER, TEXT_DARK)
        } else if hovered {
            (LEGEND_ORANGE_SOFT, AMIGA_AMBER, AMIGA_AMBER)
        } else {
            (PANEL_RECESSED, INPUT_BORDER, TEXT_SECONDARY)
        };
        let p = ui.painter();
        p.circle_filled(rect.center(), 10.5, fill);
        p.circle_stroke(rect.center(), 10.5, Stroke::new(1.0_f32, stroke));
        p.text(
            rect.center(),
            egui::Align2::CENTER_CENTER,
            "?",
            egui::FontId::proportional(12.5),
            fg,
        );
    }
    response
        .on_hover_cursor(egui::CursorIcon::PointingHand)
        .on_hover_text(tooltip)
}

/// Renders one calm guided-setup checklist step (inspired by modern dark setup wizards).
pub fn setup_step_row(
    ui: &mut Ui,
    step_num: usize,
    done: bool,
    highlight: bool,
    title: &str,
    subtitle: &str,
    action: impl FnOnce(&mut Ui),
) {
    let (bg, border) = if highlight && !done {
        (Color32::from_rgb(0x1A, 0x16, 0x14), Color32::from_rgb(0x5A, 0x33, 0x18))
    } else {
        (PANEL_RECESSED, BEVEL_HIGHLIGHT)
    };
    egui::Frame::new()
        .fill(bg)
        .corner_radius(CornerRadius::same(8))
        .inner_margin(Margin::symmetric(12, 5))
        .stroke(Stroke::new(1.0_f32, border))
        .show(ui, |ui| {
            ui.set_min_width(ui.available_width());
            ui.horizontal(|ui| {
                // Round step badge (sunset gradient while it is the current step)
                let (badge_rect, _) = ui.allocate_exact_size(Vec2::splat(24.0), Sense::hover());
                let (b_fg, b_txt) = if done {
                    ui.painter().circle_filled(badge_rect.center(), 12.0, Color32::from_rgb(0x12, 0x30, 0x24));
                    ui.painter().circle_stroke(badge_rect.center(), 12.0, Stroke::new(1.0_f32, LED_OK));
                    (LED_OK, "✓".to_owned())
                } else if highlight {
                    gradient_round_rect(ui.painter(), badge_rect, 12.0, AMIGA_AMBER, SUNSET_PINK);
                    (TEXT_DARK, step_num.to_string())
                } else {
                    ui.painter().circle_filled(badge_rect.center(), 12.0, PANEL_RAISED);
                    ui.painter().circle_stroke(badge_rect.center(), 12.0, Stroke::new(1.0_f32, INPUT_BORDER));
                    (TEXT_MUTED, step_num.to_string())
                };
                ui.painter().text(
                    badge_rect.center(),
                    egui::Align2::CENTER_CENTER,
                    b_txt,
                    egui::FontId::proportional(12.5),
                    b_fg,
                );

                ui.add_space(6.0);
                ui.vertical(|ui| {
                    ui.spacing_mut().item_spacing.y = 1.0;
                    let title_color = if highlight && !done {
                        AMIGA_AMBER
                    } else {
                        TEXT_PRIMARY
                    };
                    ui.label(
                        egui::RichText::new(title)
                            .size(13.0)
                            .strong()
                            .color(title_color),
                    );
                    ui.add(
                        egui::Label::new(
                            egui::RichText::new(subtitle)
                                .size(11.5)
                                .color(TEXT_SECONDARY),
                        )
                        .truncate(),
                    )
                    .on_hover_text(subtitle);
                });

                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    action(ui);
                });
            });
        });
}

/// Renders a compact hardware/status LED pill.
pub fn led_pill(ui: &mut Ui, label: &str, value: &str, status: LedStatus, tooltip: Option<&str>) {
    const PAD_X: f32 = 10.0;
    const DOT: f32 = 7.0;
    const GAP: f32 = 6.0;
    const HEIGHT: f32 = 26.0;
    let font = egui::FontId::proportional(11.5);
    let label_galley = ui.painter().layout_no_wrap(label.to_owned(), font.clone(), TEXT_SECONDARY);
    let value_galley = ui.painter().layout_no_wrap(value.to_owned(), font, TEXT_PRIMARY);
    let width = PAD_X + DOT + GAP + label_galley.size().x + GAP + value_galley.size().x + PAD_X;
    let (rect, resp) = ui.allocate_exact_size(Vec2::new(width, HEIGHT), Sense::hover());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.rect_filled(rect, CornerRadius::same(13), PANEL_RAISED);
        p.rect_stroke(
            rect,
            CornerRadius::same(13),
            Stroke::new(1.0_f32, BEVEL_HIGHLIGHT),
            StrokeKind::Inside,
        );
        let c = status.color();
        let dot = Pos2::new(rect.left() + PAD_X + DOT * 0.5, rect.center().y);
        p.circle_filled(dot, 4.0, Color32::from_rgba_unmultiplied(c.r(), c.g(), c.b(), 65));
        p.circle_filled(dot, 2.8, c);
        let label_x = rect.left() + PAD_X + DOT + GAP;
        let value_x = label_x + label_galley.size().x + GAP;
        let label_y = rect.center().y - label_galley.size().y * 0.5;
        let value_y = rect.center().y - value_galley.size().y * 0.5;
        p.galley(Pos2::new(label_x, label_y), label_galley, TEXT_SECONDARY);
        p.galley(Pos2::new(value_x, value_y), value_galley, TEXT_PRIMARY);
    }
    if let Some(tip) = tooltip {
        resp.on_hover_text(tip);
    }
}

/// Renders an inline warning or info banner inside a card.
pub fn callout_banner(ui: &mut Ui, status: LedStatus, text: &str) {
    callout(ui, status, text, None);
}

/// [`callout_banner`] with a button at its right; whether that was clicked.
pub fn callout_with_button(ui: &mut Ui, status: LedStatus, text: &str, button: &str) -> bool {
    callout(ui, status, text, Some(button))
}

fn callout(ui: &mut Ui, status: LedStatus, text: &str, button: Option<&str>) -> bool {
    let accent = status.color();
    let bg = match status {
        LedStatus::Warn => Color32::from_rgb(0x27, 0x1E, 0x12),
        LedStatus::Error => Color32::from_rgb(0x2B, 0x15, 0x18),
        LedStatus::Ok => Color32::from_rgb(0x11, 0x26, 0x1B),
        LedStatus::Info => Color32::from_rgb(0x12, 0x1E, 0x2B),
    };
    egui::Frame::new()
        .fill(bg)
        .corner_radius(CornerRadius::same(6))
        .inner_margin(Margin::symmetric(10, 7))
        .stroke(Stroke::new(1.0_f32, accent))
        .show(ui, |ui| {
            let tag = match status {
                LedStatus::Warn => "WARNING",
                LedStatus::Error => "ERROR",
                LedStatus::Ok => "READY",
                LedStatus::Info => "NOTE",
            };
            let words = |ui: &mut Ui| {
                ui.horizontal_wrapped(|ui| {
                    ui.label(egui::RichText::new(tag).size(11.0).strong().color(accent));
                    ui.label(egui::RichText::new(text).size(11.5).color(TEXT_PRIMARY));
                });
            };
            let Some(button) = button else {
                words(ui);
                return false;
            };
            // The words take what the button leaves, and the button stands in the middle of them.
            let font = egui::FontId::proportional(12.5);
            let own = ui.painter().layout_no_wrap(button.to_owned(), font, TEXT_DARK).size().x
                + 2.0 * ui.spacing().button_padding.x;
            let rest = ui.available_width() - own - ui.spacing().item_spacing.x;
            ui.horizontal(|ui| {
                ui.vertical(|ui| {
                    ui.set_width(rest.max(0.0));
                    words(ui);
                });
                orange_button(ui, button).clicked()
            })
            .inner
        })
        .inner
}

/// Primary CTA button in vibrant Legend Orange (`#F97316`) with crisp dark text.
pub fn amber_cta_button(ui: &mut Ui, label: &str, enabled: bool) -> egui::Response {
    let desired = Vec2::new(152.0, 38.0);
    let (rect, response) = ui.allocate_exact_size(
        desired,
        if enabled { Sense::click() } else { Sense::hover() },
    );
    if ui.is_rect_visible(rect) {
        let text_color = if enabled { TEXT_DARK } else { TEXT_MUTED };
        let p = ui.painter();
        let radius = rect.height() * 0.5;
        if !enabled {
            p.rect_filled(rect, CornerRadius::same(radius as u8), PANEL_RAISED);
            p.rect_stroke(
                rect,
                CornerRadius::same(radius as u8),
                Stroke::new(1.0_f32, BEVEL_HIGHLIGHT),
                StrokeKind::Inside,
            );
        } else {
            // Vice-sunset pill: orange to pink, brighter on hover, deeper when pressed.
            let (left, right) = if response.is_pointer_button_down_on() {
                (LEGEND_ORANGE_PRESSED, Color32::from_rgb(0xE0, 0x2E, 0x6A))
            } else if response.hovered() {
                (AMIGA_AMBER_HOVER, Color32::from_rgb(0xFF, 0x58, 0x92))
            } else {
                (AMIGA_AMBER, SUNSET_PINK)
            };
            gradient_round_rect(p, rect, radius, left, right);
        }
        p.text(
            rect.center(),
            egui::Align2::CENTER_CENTER,
            label,
            egui::FontId::proportional(14.0),
            text_color,
        );
    }
    if enabled {
        response.on_hover_cursor(egui::CursorIcon::PointingHand)
    } else {
        response
    }
}

/// Compact orange action button (for setup CTAs and modal primary actions).
pub fn orange_button(ui: &mut Ui, label: &str) -> egui::Response {
    orange_button_of(ui, label, 32.0)
}

/// [`orange_button`] as high as a form's rows.
pub fn orange_row_button(ui: &mut Ui, label: &str) -> egui::Response {
    orange_button_of(ui, label, 26.0)
}

fn orange_button_of(ui: &mut Ui, label: &str, height: f32) -> egui::Response {
    ui.add(
        egui::Button::new(egui::RichText::new(label).size(12.5).strong().color(TEXT_DARK))
            .fill(AMIGA_AMBER)
            .stroke(Stroke::new(1.0_f32, AMIGA_AMBER_HOVER))
            .corner_radius(CornerRadius::same(6))
            .min_size(Vec2::new(0.0, height)),
    )
    .on_hover_cursor(egui::CursorIcon::PointingHand)
}

/// Draws a sleek Obsidian secondary button.
pub fn steel_button(ui: &mut Ui, label: &str) -> egui::Response {
    ui.add(
        egui::Button::new(egui::RichText::new(label).size(12.0).color(TEXT_PRIMARY))
            .fill(PANEL_RAISED)
            .stroke(Stroke::new(1.0_f32, INPUT_BORDER))
            .corner_radius(CornerRadius::same(6))
            .min_size(Vec2::new(0.0, 30.0)),
    )
    .on_hover_cursor(egui::CursorIcon::PointingHand)
}

/// Draws a restrained danger button for explicit cache actions.
pub fn danger_button(ui: &mut Ui, label: &str) -> egui::Response {
    ui.add(
        egui::Button::new(egui::RichText::new(label).size(12.0).color(TEXT_PRIMARY))
            .fill(Color32::from_rgb(0x36, 0x17, 0x1B))
            .stroke(Stroke::new(1.0_f32, LED_ERR))
            .corner_radius(CornerRadius::same(6))
            .min_size(Vec2::new(0.0, 30.0)),
    )
    .on_hover_cursor(egui::CursorIcon::PointingHand)
}

/// Fixed width of every form ComboBox (`combo_row`).
/// Sized so 2-column forms fit comfortably beside the left sidebar in all 6 languages.
pub const COMBO_WIDTH: f32 = 226.0;

/// Vertical spacing between form grid rows (`egui::Grid::spacing`).
pub const FORM_ROW_SPACING: f32 = 5.0;

/// Renders a compact single-line labeled ComboBox row aligned in a two-column form grid.
pub fn combo_row(
    ui: &mut Ui,
    id_salt: &str,
    label: &str,
    hint: &str,
    current: &mut String,
    choices: &[(&str, &str)],
) -> bool {
    let mut changed = false;
    let lbl = ui.label(egui::RichText::new(label).size(12.0).strong().color(TEXT_PRIMARY));
    if !hint.is_empty() {
        lbl.on_hover_text(hint);
    }
    let selected_text = choices
        .iter()
        .find(|(k, _)| k.eq_ignore_ascii_case(current))
        .map_or(current.as_str(), |(_, l)| *l)
        .to_owned();
    let combo = ui
        .scope(|ui| {
            ui.set_max_width(COMBO_WIDTH);
            ui.spacing_mut().button_padding.y = 3.5;
            egui::ComboBox::from_id_salt(id_salt)
                .selected_text(egui::RichText::new(&selected_text).color(TEXT_PRIMARY))
                .width(COMBO_WIDTH)
                .truncate()
                .show_ui(ui, |ui| {
                    for &(value, display) in choices {
                        let is_sel = current.eq_ignore_ascii_case(value);
                        if ui.selectable_label(is_sel, display).clicked() && !is_sel {
                            *current = value.to_owned();
                            changed = true;
                        }
                    }
                })
        })
        .inner;
    let tip = if hint.is_empty() {
        selected_text
    } else {
        format!("{selected_text}\n\n{hint}")
    };
    combo.response.on_hover_text(tip);
    ui.end_row();
    changed
}

/// Draws a sleek Legend Orange segmented toggle button (e.g. Series X / Series S).
pub fn segment_button(ui: &mut Ui, label: &str, selected: bool) -> egui::Response {
    let (fill, stroke_color, text_color) = if selected {
        (LEGEND_ORANGE_SOFT, AMIGA_AMBER, TEXT_PRIMARY)
    } else {
        (PANEL_RAISED, INPUT_BORDER, TEXT_SECONDARY)
    };
    ui.add(
        egui::Button::new(
            egui::RichText::new(label)
                .size(12.0)
                .strong()
                .color(text_color),
        )
        .fill(fill)
        .stroke(Stroke::new(if selected { 1.3_f32 } else { 1.0_f32 }, stroke_color))
        .corner_radius(CornerRadius::same(6))
        .min_size(Vec2::new(86.0, 26.0)),
    )
    .on_hover_cursor(egui::CursorIcon::PointingHand)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn workbench_style_locks_dark_inputs_under_both_os_themes() {
        let ctx = egui::Context::default();
        apply_workbench_style(&ctx);
        for theme in [egui::Theme::Dark, egui::Theme::Light] {
            let style = ctx.style_of(theme);
            assert!(style.visuals.dark_mode);
            assert_eq!(style.visuals.extreme_bg_color, INPUT_BG);
            assert_eq!(style.visuals.override_text_color, Some(TEXT_PRIMARY));
            assert_eq!(style.visuals.widgets.open.bg_fill, PANEL_HOVER);
        }
    }

    #[test]
    fn responsive_scale_adapts_from_768p_through_4k_without_clipping() {
        let (z1080, [w1080, h1080]) = compute_responsive_scale(1920.0, 1080.0, 1.0);
        assert!((z1080 - 1.0).abs() < 0.05);
        assert!(w1080 <= 1805.0 && h1080 <= 940.0);

        let (z1440, [w1440, h1440]) = compute_responsive_scale(2560.0, 1440.0, 1.0);
        assert!((1.25..=1.40).contains(&z1440), "z1440={z1440}");
        assert!(w1440 >= 1580.0 && h1440 >= 1000.0);

        let (z4k_100, [w4k, h4k]) = compute_responsive_scale(3840.0, 2160.0, 1.0);
        assert!((1.85..=2.10).contains(&z4k_100), "z4k_100={z4k_100}");
        assert!(w4k >= 2350.0 && h4k >= 1500.0);

        let (z4k_200, [w4k2, h4k2]) = compute_responsive_scale(3840.0, 2160.0, 2.0);
        assert!((z4k_200 - 1.0).abs() < 0.05, "z4k_200={z4k_200}");
        assert!((w4k2 * 2.0) >= 2400.0 && (h4k2 * 2.0) <= 2000.0);

        let (z768, [w768, h768]) = compute_responsive_scale(1366.0, 768.0, 1.0);
        assert!(z768 < 0.85, "z768={z768}");
        assert!(w768 <= 1285.0 && h768 <= 660.0);

        assert_eq!(compute_c64_intro_size(1920, 1080), (768, 544));
        assert_eq!(compute_c64_intro_size(2560, 1440), (1152, 816));
        assert_eq!(compute_c64_intro_size(3840, 2160), (1536, 1088));
    }
}
