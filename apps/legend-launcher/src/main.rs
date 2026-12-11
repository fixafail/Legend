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

    let pending_launch: Arc<Mutex<Option<LaunchPlan>>> = Arc::new(Mutex::new(None));
    let mut viewport = egui::ViewportBuilder::default()
        .with_title(format!("Legend Launcher · {}", version_badge()))
        .with_inner_size([1260.0, 840.0])
        .with_min_inner_size([1140.0, 760.0])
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
        Box::new(move |cc| Ok(Box::new(LegendApp::new(cc, launch_slot)))),
    );

    // GUI & OpenGL context are now completely torn down.
    // Execute warm direct launch (0 ms) or cold Win32-GDI C64 prestart handoff.
    if let Ok(mut guard) = pending_launch.lock()
        && let Some(plan) = guard.take()
    {
        let _ = execute_handoff(plan);
    }
}
