// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

//! Legend — Unified single-binary Xbox Series compatibility layer and
//! native modernized C64 / Amiga Workbench launcher (`Legend.exe`).
//!
//! - CLI / Engine mode (`Legend.exe run ...`, `translate`, `zip-logs`, `nv-profile`, ...):
//!   dispatches immediately to `larp::run_cli()` without ever initializing `egui` or
//!   loading `opengl32.dll` (delay-loaded) — 0 bytes GUI overhead in-game.
//! - Double-click / GUI mode (no arguments): opens the Workbench launcher, closes the
//!   GUI and OpenGL context completely on Launch, then spawns a fresh `Legend.exe run ...`
//!   process (warm cache = 0 ms direct launch; cold cache = native Win32-GDI C64 intro).

/// Same mimalloc v3 global allocator as `apps/larp` so engine mode has identical
/// per-thread heap behavior and performance.
#[cfg(not(feature = "diagnostics"))]
#[global_allocator]
static HEAP: mimalloc::MiMalloc = mimalloc::MiMalloc;

#[cfg(feature = "diagnostics")]
#[global_allocator]
static HEAP: larp_gpu::Counting<mimalloc::MiMalloc> = larp_gpu::Counting(mimalloc::MiMalloc);

mod app;
mod c64_intro;
mod config;
mod dlss_install;
mod i18n;
mod importer;
mod launcher;
mod optiscaler;
mod ray_reconstruction;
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
    // Ensure MSVC keeps both Agility SDK data symbols exported in `Legend.exe`.
    std::hint::black_box((&larp::D3D12SDKVersion, &larp::D3D12SDKPath));

    // Pure-Rust self-update applier sub-mode:
    // `Legend.exe --apply-update <staging_dir> <target_dir> <parent_pid>`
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
    // `Legend.exe --cleanup-staging <staging_dir> <applier_pid>`
    let is_cleanup_only = args.get(1).is_some_and(|a| a == "--cleanup-staging");
    if is_cleanup_only
        && let (Some(staging), Some(pid_str)) = (args.get(2), args.get(3))
    {
        let staging_path = PathBuf::from(staging);
        let applier_pid = pid_str.parse::<u32>().unwrap_or(0);
        std::thread::spawn(move || {
            updater::cleanup_staging_dir_safely(&staging_path, applier_pid);
        });
    }

    // Any other CLI argument (run, translate, zip-logs, config, nv-profile, --help, ...)
    // runs the compatibility layer engine directly — zero egui / zero opengl32.dll loaded!
    if args.len() > 1 && !is_cleanup_only {
        attach_parent_console_if_present();
        // Started by the game before it (F10's restart): no launcher is there to say what went wrong.
        let restarted = std::env::var_os(larp_hle::modules::lifecycle::RELAUNCHED_FROM).is_some();
        if let Err(err) = larp::run_cli() {
            eprintln!("Error: {err:#}");
            if restarted {
                launcher::show_error_dialog("Legend — Launch Failed", &format!("{err:#}"));
            }
            std::process::exit(1);
        }
        return;
    }

    // Match engine mode before the first D3D12 device, including the inbox fallback.
    larp::choose_agility();
    let (phys_w, phys_h, os_scale) = detect_primary_monitor_metrics();
    let (initial_zoom, [init_w, init_h]) = compute_responsive_scale(phys_w, phys_h, os_scale);

    let pending_launch: Arc<Mutex<Option<LaunchPlan>>> = Arc::new(Mutex::new(None));
    let mut viewport = egui::ViewportBuilder::default()
        .with_title(format!("Legend - Fidelity first. · {}", version_badge()))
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
        && let Err(err) = execute_handoff(plan)
    {
        launcher::show_error_dialog(
            "Legend — Launch Failed",
            &format!("Legend could not start:\n\n{err:#}"),
        );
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

/// Attaches to an interactive parent console (PowerShell / CMD) when `Legend.exe`
/// is invoked with CLI arguments, without opening a console window on double-click
/// and without disturbing redirected stdout/stderr files like `play.log`.
#[cfg(windows)]
fn attach_parent_console_if_present() {
    use windows_sys::Win32::System::Console::{ATTACH_PARENT_PROCESS, AttachConsole};
    // SAFETY: Standard Win32 call; fails harmlessly if there is no parent console.
    unsafe {
        let _ = AttachConsole(ATTACH_PARENT_PROCESS);
    }
}

#[cfg(not(windows))]
fn attach_parent_console_if_present() {}
