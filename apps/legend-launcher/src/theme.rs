//! Modernized C64 / Amiga Workbench & Demoscene visual theme for Legend.
//!
//! Palette harmonized directly with `assets/ui/banner.png` and `assets/ui/icon.png`.

use egui::epaint::{Mesh, Shape, Vertex};
use egui::{Color32, CornerRadius, Margin, Pos2, Rect, Sense, Stroke, StrokeKind, Ui, Vec2, Visuals};

/// Logical design canvas dimensions (in egui points) where all 4 tabs fit
/// completely with zero vertical or horizontal scrollbars.
pub const DESIGN_WIDTH: f32 = 1280.0;
pub const DESIGN_HEIGHT: f32 = 820.0;

/// Computes the responsive `(egui_zoom_factor, [logical_w, logical_h])` for a
/// monitor's physical resolution `(phys_w, phys_h)` and OS DPI scale `os_scale`.
///
/// Guarantees:
/// - All 4 Workbench tabs always receive the exact `DESIGN_WIDTH x DESIGN_HEIGHT`
///   logical layout canvas (zero scrollbars).
/// - On 1440p and 4K displays (even at 100% Windows scaling), the window, fonts,
///   and controls scale up proportionally so the launcher is never a postage stamp.
/// - On smaller laptop displays (e.g. 1366x768) or high OS scaling on 1080p, the
///   window scales down gracefully so it never clips behind the taskbar.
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

/// Deep C64 night indigo canvas (`#111428`).
pub const CANVAS_BG: Color32 = Color32::from_rgb(0x11, 0x14, 0x28);
/// Amiga Workbench recessed panel (`#181D38`).
pub const PANEL_RECESSED: Color32 = Color32::from_rgb(0x18, 0x1D, 0x38);
/// Amiga Workbench raised steel panel (`#21284C`).
pub const PANEL_RAISED: Color32 = Color32::from_rgb(0x21, 0x28, 0x4C);
/// Interactive hover surface (`#29325E`).
pub const PANEL_HOVER: Color32 = Color32::from_rgb(0x29, 0x32, 0x5E);
/// Crisp top/left bevel highlight (`#354275`).
pub const BEVEL_HIGHLIGHT: Color32 = Color32::from_rgb(0x35, 0x42, 0x75);
/// Crisp bottom/right bevel shadow (`#0A0D1A`).
pub const BEVEL_SHADOW: Color32 = Color32::from_rgb(0x0A, 0x0D, 0x1A);

/// C64 Cyan active accent (`#6FD3FF`).
pub const C64_CYAN: Color32 = Color32::from_rgb(0x6F, 0xD3, 0xFF);
/// Warm Amiga Amber primary CTA (`#F29F3D`).
pub const AMIGA_AMBER: Color32 = Color32::from_rgb(0xF2, 0x9F, 0x3D);
/// Amiga Amber hover tint (`#FFB254`).
pub const AMIGA_AMBER_HOVER: Color32 = Color32::from_rgb(0xFF, 0xB2, 0x54);

/// Healthy LED (`#3DD68C`).
pub const LED_OK: Color32 = Color32::from_rgb(0x3D, 0xD6, 0x8C);
/// Warning LED (`#F2B84B`).
pub const LED_WARN: Color32 = Color32::from_rgb(0xF2, 0xB8, 0x4B);
/// Error LED (`#F25F5C`).
pub const LED_ERR: Color32 = Color32::from_rgb(0xF2, 0x5F, 0x5C);

/// Deep recessed input well (`#0D1124`) for TextEdit fields.
pub const INPUT_BG: Color32 = Color32::from_rgb(0x0D, 0x11, 0x24);
/// Crisp border for inactive inputs and dropdowns (`#46568E`).
pub const INPUT_BORDER: Color32 = Color32::from_rgb(0x46, 0x56, 0x8E);

pub const TEXT_PRIMARY: Color32 = Color32::from_rgb(0xEB, 0xF1, 0xFF);
pub const TEXT_SECONDARY: Color32 = Color32::from_rgb(0xBC, 0xC7, 0xE4);
pub const TEXT_MUTED: Color32 = Color32::from_rgb(0x96, 0xA5, 0xCB);
pub const TEXT_DARK: Color32 = Color32::from_rgb(0x0E, 0x11, 0x22);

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

/// Applies the Legend C64/Amiga Workbench theme to the egui context.
///
/// Forces Dark theme preference AND installs identical Workbench visuals for
/// both `Theme::Dark` and `Theme::Light` so Windows Light Mode or live OS
/// theme changes can never revert inputs/popups to white `Visuals::light()`.
pub fn apply_workbench_style(ctx: &egui::Context) {
    ctx.set_theme(egui::ThemePreference::Dark);

    let mut style = (*ctx.style_of(egui::Theme::Dark)).clone();
    style.spacing.item_spacing = Vec2::new(10.0, 8.0);
    style.spacing.button_padding = Vec2::new(12.0, 6.0);
    style.spacing.combo_width = 230.0;
    style.spacing.scroll.bar_width = 8.0;

    let mut visuals = Visuals::dark();
    visuals.dark_mode = true;
    visuals.panel_fill = CANVAS_BG;
    visuals.window_fill = PANEL_RECESSED;
    visuals.extreme_bg_color = INPUT_BG;
    visuals.faint_bg_color = PANEL_RECESSED;
    visuals.code_bg_color = Color32::from_rgb(0x0F, 0x13, 0x26);
    visuals.override_text_color = Some(TEXT_PRIMARY);
    visuals.selection.bg_fill = Color32::from_rgba_unmultiplied(0x6F, 0xD3, 0xFF, 0x4C);
    visuals.selection.stroke = Stroke::new(1.0_f32, C64_CYAN);
    visuals.text_cursor.stroke = Stroke::new(2.0_f32, C64_CYAN);

    visuals.widgets.noninteractive.bg_fill = PANEL_RECESSED;
    visuals.widgets.noninteractive.weak_bg_fill = PANEL_RECESSED;
    visuals.widgets.noninteractive.bg_stroke = Stroke::new(1.0_f32, BEVEL_HIGHLIGHT);
    visuals.widgets.noninteractive.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    visuals.widgets.noninteractive.corner_radius = CornerRadius::same(4);

    visuals.widgets.inactive.bg_fill = PANEL_RAISED;
    visuals.widgets.inactive.weak_bg_fill = PANEL_RAISED;
    visuals.widgets.inactive.bg_stroke = Stroke::new(1.0_f32, INPUT_BORDER);
    visuals.widgets.inactive.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    visuals.widgets.inactive.corner_radius = CornerRadius::same(4);

    visuals.widgets.hovered.bg_fill = PANEL_HOVER;
    visuals.widgets.hovered.weak_bg_fill = PANEL_HOVER;
    visuals.widgets.hovered.bg_stroke = Stroke::new(1.2_f32, C64_CYAN);
    visuals.widgets.hovered.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    visuals.widgets.hovered.corner_radius = CornerRadius::same(4);

    visuals.widgets.active.bg_fill = Color32::from_rgb(0x2E, 0x3A, 0x6E);
    visuals.widgets.active.weak_bg_fill = Color32::from_rgb(0x2E, 0x3A, 0x6E);
    visuals.widgets.active.bg_stroke = Stroke::new(1.5_f32, C64_CYAN);
    visuals.widgets.active.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    visuals.widgets.active.corner_radius = CornerRadius::same(4);

    visuals.widgets.open.bg_fill = PANEL_HOVER;
    visuals.widgets.open.weak_bg_fill = PANEL_HOVER;
    visuals.widgets.open.bg_stroke = Stroke::new(1.2_f32, C64_CYAN);
    visuals.widgets.open.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);
    visuals.widgets.open.corner_radius = CornerRadius::same(4);

    visuals.window_stroke = Stroke::new(1.0_f32, BEVEL_HIGHLIGHT);
    visuals.window_corner_radius = CornerRadius::same(5);

    style.visuals = visuals;
    ctx.set_style_of(egui::Theme::Dark, style.clone());
    ctx.set_style_of(egui::Theme::Light, style);
}

/// Renders a high-contrast recessed single-line input field in Workbench style.
pub fn workbench_text_edit(
    ui: &mut Ui,
    value: &mut String,
    hint: &str,
    desired_width: f32,
) -> egui::Response {
    ui.add(
        egui::TextEdit::singleline(value)
            .background_color(INPUT_BG)
            .text_color(TEXT_PRIMARY)
            .hint_text(egui::RichText::new(hint).color(TEXT_MUTED))
            .margin(Margin::symmetric(8, 6))
            .desired_width(desired_width),
    )
}

/// Paints a crisp 2px horizontal Amiga Copperbar gradient (C64 Cyan -> Amiga Amber).
pub fn paint_copperbar(ui: &mut Ui, height: f32) {
    let width = ui.available_width().max(1.0);
    let (rect, _) = ui.allocate_exact_size(Vec2::new(width, height), Sense::hover());
    if !ui.is_rect_visible(rect) {
        return;
    }

    let stops: [(f32, Color32); 5] = [
        (0.00, C64_CYAN),
        (0.32, Color32::from_rgb(0x88, 0xE1, 0xE6)),
        (0.55, Color32::from_rgb(0xE8, 0xC6, 0x7A)),
        (0.80, AMIGA_AMBER),
        (1.00, Color32::from_rgb(0xD4, 0x7A, 0x26)),
    ];

    let mut mesh = Mesh::default();
    let uv = Pos2::ZERO;
    for window in stops.windows(2) {
        let (t0, c0) = window[0];
        let (t1, c1) = window[1];
        let x0 = egui::lerp(rect.left()..=rect.right(), t0);
        let x1 = egui::lerp(rect.left()..=rect.right(), t1);
        let base = mesh.vertices.len() as u32;
        mesh.vertices.push(Vertex { pos: Pos2::new(x0, rect.top()), uv, color: c0 });
        mesh.vertices.push(Vertex { pos: Pos2::new(x1, rect.top()), uv, color: c1 });
        mesh.vertices.push(Vertex { pos: Pos2::new(x1, rect.bottom()), uv, color: c1 });
        mesh.vertices.push(Vertex { pos: Pos2::new(x0, rect.bottom()), uv, color: c0 });
        mesh.indices.extend_from_slice(&[base, base + 1, base + 2, base, base + 2, base + 3]);
    }
    ui.painter().add(Shape::mesh(mesh));
}

/// Draws an Amiga Workbench beveled steel card container (`#181D38`) with crisp
/// 1px highlight (top/left) and shadow (bottom/right) bevel lines.
pub fn workbench_card<R>(ui: &mut Ui, add_contents: impl FnOnce(&mut Ui) -> R) -> R {
    let frame = egui::Frame::new()
        .fill(PANEL_RECESSED)
        .corner_radius(CornerRadius::same(4))
        .inner_margin(Margin::same(14))
        .stroke(Stroke::new(1.0_f32, BEVEL_SHADOW));

    let prepared = frame.show(ui, add_contents);
    let rect = prepared.response.rect;
    let p = ui.painter();
    // Crisp 1px Amiga bevel: top/left highlight, bottom/right shadow.
    p.line_segment(
        [Pos2::new(rect.left() + 1.0, rect.top() + 0.5), Pos2::new(rect.right() - 1.0, rect.top() + 0.5)],
        Stroke::new(1.0_f32, BEVEL_HIGHLIGHT),
    );
    p.line_segment(
        [Pos2::new(rect.left() + 0.5, rect.top() + 1.0), Pos2::new(rect.left() + 0.5, rect.bottom() - 1.0)],
        Stroke::new(1.0_f32, BEVEL_HIGHLIGHT),
    );
    p.line_segment(
        [Pos2::new(rect.left() + 1.0, rect.bottom() - 0.5), Pos2::new(rect.right() - 1.0, rect.bottom() - 0.5)],
        Stroke::new(1.0_f32, BEVEL_SHADOW),
    );
    p.line_segment(
        [Pos2::new(rect.right() - 0.5, rect.top() + 1.0), Pos2::new(rect.right() - 0.5, rect.bottom() - 1.0)],
        Stroke::new(1.0_f32, BEVEL_SHADOW),
    );
    prepared.inner
}

/// Draws a restrained uppercase cyan section heading with a subtle divider.
pub fn section_heading(ui: &mut Ui, title: &str) {
    ui.horizontal(|ui| {
        ui.label(
            egui::RichText::new(title.to_uppercase())
                .size(11.5)
                .strong()
                .color(C64_CYAN),
        );
    });
    let width = ui.available_width();
    let (rect, _) = ui.allocate_exact_size(Vec2::new(width, 4.0), Sense::hover());
    ui.painter().line_segment(
        [Pos2::new(rect.left(), rect.center().y), Pos2::new(rect.right(), rect.center().y)],
        Stroke::new(1.0_f32, Color32::from_rgb(0x28, 0x32, 0x5A)),
    );
    ui.add_space(4.0);
}

/// Renders a compact hardware/status LED pill.
///
/// Measured first and allocated as ONE widget, so `ui.horizontal_wrapped` can
/// wrap pills onto the next line instead of running past the card's edge (a
/// `Frame` with an inner layout cannot be wrapped: its size is only known after
/// it was placed).
pub fn led_pill(ui: &mut Ui, label: &str, value: &str, status: LedStatus, tooltip: Option<&str>) {
    const PAD_X: f32 = 10.0;
    const DOT: f32 = 8.0;
    const GAP: f32 = 6.0;
    const HEIGHT: f32 = 28.0;
    let font = egui::FontId::proportional(11.5);
    let label_galley = ui.painter().layout_no_wrap(label.to_owned(), font.clone(), TEXT_SECONDARY);
    let value_galley = ui.painter().layout_no_wrap(value.to_owned(), font, TEXT_PRIMARY);
    let width = PAD_X + DOT + GAP + label_galley.size().x + GAP + value_galley.size().x + PAD_X;
    let (rect, resp) = ui.allocate_exact_size(Vec2::new(width, HEIGHT), Sense::hover());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.rect_filled(rect, CornerRadius::same(12), PANEL_RAISED);
        p.rect_stroke(rect, CornerRadius::same(12), Stroke::new(1.0_f32, BEVEL_HIGHLIGHT), StrokeKind::Inside);
        let c = status.color();
        let dot = Pos2::new(rect.left() + PAD_X + DOT * 0.5, rect.center().y);
        p.circle_filled(dot, 4.0, Color32::from_rgba_unmultiplied(c.r(), c.g(), c.b(), 65));
        p.circle_filled(dot, 3.0, c);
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

/// Renders an inline warning or info banner inside a Workbench card.
pub fn callout_banner(ui: &mut Ui, status: LedStatus, text: &str) {
    let accent = status.color();
    let bg = match status {
        LedStatus::Warn => Color32::from_rgb(0x2E, 0x26, 0x1A),
        LedStatus::Error => Color32::from_rgb(0x30, 0x19, 0x21),
        LedStatus::Ok => Color32::from_rgb(0x14, 0x2C, 0x26),
        LedStatus::Info => Color32::from_rgb(0x16, 0x24, 0x3E),
    };
    egui::Frame::new()
        .fill(bg)
        .corner_radius(CornerRadius::same(4))
        .inner_margin(Margin::symmetric(10, 7))
        .stroke(Stroke::new(1.0_f32, accent))
        .show(ui, |ui| {
            ui.horizontal_wrapped(|ui| {
                let tag = match status {
                    LedStatus::Warn => "WARNING",
                    LedStatus::Error => "ERROR",
                    LedStatus::Ok => "READY",
                    LedStatus::Info => "NOTE",
                };
                ui.label(egui::RichText::new(tag).size(11.0).strong().color(accent));
                ui.label(egui::RichText::new(text).size(12.0).color(TEXT_PRIMARY));
            });
        });
}

/// Primary CTA button in warm Amiga Amber (`#F29F3D`) with dark high-contrast text.
pub fn amber_cta_button(ui: &mut Ui, label: &str, enabled: bool) -> egui::Response {
    let desired = Vec2::new(196.0, 40.0);
    let (rect, response) = ui.allocate_exact_size(
        desired,
        if enabled { Sense::click() } else { Sense::hover() },
    );
    if ui.is_rect_visible(rect) {
        let fill = if !enabled {
            Color32::from_rgb(0x52, 0x45, 0x35)
        } else if response.is_pointer_button_down_on() {
            Color32::from_rgb(0xDA, 0x89, 0x29)
        } else if response.hovered() {
            AMIGA_AMBER_HOVER
        } else {
            AMIGA_AMBER
        };
        let text_color = if enabled { TEXT_DARK } else { TEXT_MUTED };
        let p = ui.painter();
        p.rect_filled(rect, CornerRadius::same(4), fill);
        p.rect_stroke(
            rect,
            CornerRadius::same(4),
            Stroke::new(
                1.0_f32,
                if enabled {
                    Color32::from_rgb(0xFF, 0xD3, 0x8C)
                } else {
                    BEVEL_SHADOW
                },
            ),
            StrokeKind::Inside,
        );
        p.text(
            rect.center(),
            egui::Align2::CENTER_CENTER,
            label,
            egui::FontId::proportional(14.5),
            text_color,
        );
    }
    response
}

/// Draws a clean beveled Workbench secondary button.
pub fn steel_button(ui: &mut Ui, label: &str) -> egui::Response {
    ui.add(
        egui::Button::new(egui::RichText::new(label).size(12.5).color(TEXT_PRIMARY))
            .fill(PANEL_RAISED)
            .stroke(Stroke::new(1.0_f32, BEVEL_HIGHLIGHT))
            .min_size(Vec2::new(0.0, 32.0)),
    )
}

/// Draws a restrained danger button for explicit cache actions.
pub fn danger_button(ui: &mut Ui, label: &str) -> egui::Response {
    ui.add(
        egui::Button::new(egui::RichText::new(label).size(12.5).color(TEXT_PRIMARY))
            .fill(Color32::from_rgb(0x3D, 0x1E, 0x26))
            .stroke(Stroke::new(1.0_f32, LED_ERR))
            .min_size(Vec2::new(0.0, 32.0)),
    )
}

/// Fixed width of every form ComboBox (`combo_row`).
pub const COMBO_WIDTH: f32 = 255.0;

/// Vertical spacing between form grid rows (`egui::Grid::spacing`).
pub const FORM_ROW_SPACING: f32 = 4.0;

/// Renders a compact single-line labeled ComboBox row aligned in a two-column form grid.
/// The explanatory `hint` appears cleanly as a hover tooltip so all tabs fit without scrollbars.
///
/// The box is exactly [`COMBO_WIDTH`] wide: a selected label longer than that is
/// truncated (full text on hover) instead of widening the column past its card,
/// which egui's grid cells otherwise do (`TextWrapMode::Extend`).
pub fn combo_row(
    ui: &mut Ui,
    id_salt: &str,
    label: &str,
    hint: &str,
    current: &mut String,
    choices: &[(&str, &str)],
) -> bool {
    let mut changed = false;
    let lbl = ui.label(egui::RichText::new(label).size(12.5).strong().color(TEXT_PRIMARY));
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
            ui.spacing_mut().button_padding.y = 3.0;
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
    let tip = if hint.is_empty() { selected_text } else { format!("{selected_text}\n\n{hint}") };
    combo.response.on_hover_text(tip);
    ui.end_row();
    changed
}

/// Draws a crisp Workbench segmented toggle button (e.g. Series X / Series S).
pub fn segment_button(ui: &mut Ui, label: &str, selected: bool) -> egui::Response {
    let (fill, stroke_color, text_color) = if selected {
        (Color32::from_rgb(0x1C, 0x35, 0x5C), C64_CYAN, TEXT_PRIMARY)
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
        .min_size(Vec2::new(92.0, 26.0)),
    )
}

/// Draws a clean Workbench tab button with an active cyan bottom indicator bar.
pub fn tab_button(ui: &mut Ui, label: &str, active: bool) -> egui::Response {
    let desired = Vec2::new(138.0, 34.0);
    let (rect, response) = ui.allocate_exact_size(desired, Sense::click());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let bg = if active {
            PANEL_RAISED
        } else if response.hovered() {
            Color32::from_rgb(0x1C, 0x22, 0x40)
        } else {
            Color32::TRANSPARENT
        };
        if bg != Color32::TRANSPARENT {
            p.rect_filled(rect, CornerRadius::same(4), bg);
        }
        if active {
            p.rect_stroke(
                rect,
                CornerRadius::same(4),
                Stroke::new(1.0_f32, BEVEL_HIGHLIGHT),
                StrokeKind::Inside,
            );
            p.rect_filled(
                Rect::from_min_max(
                    Pos2::new(rect.left() + 8.0, rect.bottom() - 2.5),
                    Pos2::new(rect.right() - 8.0, rect.bottom() - 0.5),
                ),
                CornerRadius::same(1),
                C64_CYAN,
            );
        }
        p.text(
            rect.center(),
            egui::Align2::CENTER_CENTER,
            label,
            egui::FontId::proportional(12.5),
            if active { C64_CYAN } else { TEXT_SECONDARY },
        );
    }
    response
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
        // 1080p @ 100%: 1:1 crisp logical layout.
        let (z1080, [w1080, h1080]) = compute_responsive_scale(1920.0, 1080.0, 1.0);
        assert!((z1080 - 1.0).abs() < 0.05);
        assert!(w1080 <= 1805.0 && h1080 <= 940.0);

        // 1440p @ 100%: scales up cleanly (~1.3x) so text isn't tiny.
        let (z1440, [w1440, h1440]) = compute_responsive_scale(2560.0, 1440.0, 1.0);
        assert!((1.25..=1.40).contains(&z1440), "z1440={z1440}");
        assert!(w1440 >= 1580.0 && h1440 >= 1000.0);

        // 4K @ 100% (no Windows DPI scaling): scales up ~2x, never a postage stamp!
        let (z4k_100, [w4k, h4k]) = compute_responsive_scale(3840.0, 2160.0, 1.0);
        assert!((1.85..=2.10).contains(&z4k_100), "z4k_100={z4k_100}");
        assert!(w4k >= 2350.0 && h4k >= 1500.0);

        // 4K @ 200%: physical size stays generous (~2560x1640) at zoom ~1.0.
        let (z4k_200, [w4k2, h4k2]) = compute_responsive_scale(3840.0, 2160.0, 2.0);
        assert!((z4k_200 - 1.0).abs() < 0.05, "z4k_200={z4k_200}");
        assert!((w4k2 * 2.0) >= 2400.0 && (h4k2 * 2.0) <= 2000.0);

        // 1366x768 laptop @ 100%: scales down cleanly to fit above taskbar.
        let (z768, [w768, h768]) = compute_responsive_scale(1366.0, 768.0, 1.0);
        assert!(z768 < 0.85, "z768={z768}");
        assert!(w768 <= 1285.0 && h768 <= 660.0);

        // C64 intro scales to 2x on 4K and 1.5x on 1440p.
        assert_eq!(compute_c64_intro_size(1920, 1080), (768, 544));
        assert_eq!(compute_c64_intro_size(2560, 1440), (1152, 816));
        assert_eq!(compute_c64_intro_size(3840, 2160), (1536, 1088));
    }
}
