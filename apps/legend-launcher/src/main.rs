#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

//! Legend Launcher — Native modernized C64 / Amiga Workbench launcher for Legend.
//!
//! - Uses `eframe` with `glow` renderer (zero D3D12 device created by the launcher).
//! - Warm cache launches `larp.exe` directly with 0 ms delay and exits cleanly.
//! - Cold cache closes the GUI first and opens the ultra-lightweight native Win32
//!   GDI 50-Hz C64 prestart intro ONLY until the title window appears.

mod app;
mod c64_intro;
mod config;
mod launcher;
mod settings_ini;
mod system_probe;
mod theme;
mod updater;

use std::path::PathBuf;
use std::sync::{Arc, Mutex};

use crate::app::LegendApp;
use crate::config::{decode_png_rgba, version_badge};
use crate::launcher::{LaunchPlan, execute_handoff};
use crate::theme::compute_responsive_scale;

const ICON_PNG: &[u8] = include_bytes!("../assets/ui/icon.png");

fn main() {
    // Pure-Rust self-update applier sub-mode:
    // `legend-launcher.exe --apply-update <staging_dir> <target_dir> <parent_pid>`
    let args: Vec<String> = std::env::args().collect();
    if args.get(1).is_some_and(|a| a == "--apply-update")
        && let (Some(staging), Some(target), Some(pid_str)) =
            (args.get(2), args.get(3), args.get(4))
    {
        let pid = pid_str.parse::<u32>().unwrap_or(0);
        let _ = updater::apply_staged_update_cli(
            &PathBuf::from(staging),
            &PathBuf::from(target),
            pid,
        );
        return;
    }

    // Cleanup handoff after self-update:
    // `legend-launcher.exe --cleanup-staging <staging_dir> <applier_pid>`
    if args.get(1).is_some_and(|a| a == "--cleanup-staging")
        && let (Some(staging), Some(pid_str)) = (args.get(2), args.get(3))
    {
        let staging_path = PathBuf::from(staging);
        let applier_pid = pid_str.parse::<u32>().unwrap_or(0);
        std::thread::spawn(move || {
            updater::cleanup_staging_dir_safely(&staging_path, applier_pid);
        });
    }

    let (phys_w, phys_h, os_scale) = detect_primary_monitor_metrics();
    let (initial_zoom, [init_w, init_h]) = compute_responsive_scale(phys_w, phys_h, os_scale);

    let pending_launch: Arc<Mutex<Option<LaunchPlan>>> = Arc::new(Mutex::new(None));
    let mut viewport = egui::ViewportBuilder::default()
        .with_title(format!("Legend Launcher · {}", version_badge()))
        .with_inner_size([init_w, init_h])
        .with_min_inner_size([init_w, init_h])
        .with_resizable(true);

    if let Ok((w, h, rgba)) = decode_png_rgba(ICON_PNG) {
        viewport = viewport.with_icon(Arc::new(egui::IconData {
            rgba,
            width: w,
            height: h,
        }));
    }

    let options = eframe::NativeOptions {
        viewport,
        renderer: eframe::Renderer::Glow,
        centered: true,
        ..Default::default()
    };

    let launch_slot = pending_launch.clone();
    let _ = eframe::run_native(
        "Legend Launcher",
        options,
        Box::new(move |cc| Ok(Box::new(LegendApp::new(cc, launch_slot, initial_zoom)))),
    );

    // GUI & OpenGL context are now completely torn down.
    // Execute warm direct launch (0 ms) or cold Win32-GDI C64 prestart handoff.
    if let Ok(mut guard) = pending_launch.lock()
        && let Some(plan) = guard.take()
    {
        let _ = execute_handoff(plan);
    }
}

/// Queries the primary monitor's true physical resolution and OS DPI scale
/// before window creation so the launcher opens centered at the exact right size
/// on 1080p, 1440p, and 4K displays without startup flicker.
#[cfg(windows)]
fn detect_primary_monitor_metrics() -> (f32, f32, f32) {
    use windows_sys::Win32::Graphics::Gdi::{
        DEVMODEW, ENUM_CURRENT_SETTINGS, EnumDisplaySettingsW,
    };
    use windows_sys::Win32::UI::WindowsAndMessaging::{GetSystemMetrics, SM_CXSCREEN, SM_CYSCREEN};

    // SAFETY: Standard Win32 display mode and system metrics queries.
    unsafe {
        let mut dm: DEVMODEW = std::mem::zeroed();
        dm.dmSize = std::mem::size_of::<DEVMODEW>() as u16;
        let logical_w = GetSystemMetrics(SM_CXSCREEN).max(1) as f32;
        let logical_h = GetSystemMetrics(SM_CYSCREEN).max(1) as f32;
        if EnumDisplaySettingsW(std::ptr::null(), ENUM_CURRENT_SETTINGS, &mut dm) != 0
            && dm.dmPelsWidth > 0
            && dm.dmPelsHeight > 0
        {
            let phys_w = dm.dmPelsWidth as f32;
            let phys_h = dm.dmPelsHeight as f32;
            let os_scale = (phys_w / logical_w).clamp(1.0, 4.0);
            return (phys_w, phys_h, os_scale);
        }
        (logical_w, logical_h, 1.0)
    }
}

#[cfg(not(windows))]
fn detect_primary_monitor_metrics() -> (f32, f32, f32) {
    (1920.0, 1080.0, 1.0)
}
