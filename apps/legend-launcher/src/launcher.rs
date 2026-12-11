//! Launching `larp.exe` cleanly with strict zero-artificial-wait policy:
//!
//! - Warm cache (`shaders/` populated AND `created-pipelines.bin` present):
//!   spawns `larp.exe` directly with 0 ms delay and exits the launcher immediately.
//! - Cold cache (first-time shader/pipeline work): spawns `larp.exe` writing
//!   directly to `logs/play.log`, closes the egui window, and opens the
//!   lightweight Win32 GDI 50-Hz C64 prestart intro ONLY until the game window
//!   appears (or `larp.exe` exits), then exits cleanly so 0 MB stays resident.

use std::fs::{self, File};
use std::io::{BufRead, BufReader, Seek, SeekFrom};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::time::Duration;

use anyhow::{Context, Result, bail};

use crate::c64_intro::{
    IntroHandle, boot_progress_from_log_line, parse_prewarm_line, process_has_visible_window,
    run_native_gdi_window, should_show_cold_intro, status_from_log_line,
};
use crate::config::{LauncherConfig, c64_hud_title};
use crate::settings_ini::GraphicsSettings;
use crate::system_probe::inspect_cache;

/// Everything needed to self-exec `LegendRun.exe prewarm` / `LegendRun.exe run` cleanly.
#[derive(Debug, Clone)]
pub struct LaunchPlan {
    pub runtime_exe: PathBuf,
    pub game_dir: PathBuf,
    pub working_dir: PathBuf,
    pub logs_dir: PathBuf,
    pub args: Vec<String>,
    pub envs: Vec<(String, String)>,
    pub needs_shader_prewarm: bool,
    pub show_cold_intro: bool,
}

impl LaunchPlan {
    /// Builds a validated `LaunchPlan` from the current launcher and graphics settings.
    pub fn build(
        cfg: &LauncherConfig,
        gfx: &GraphicsSettings,
        vram_gib: f64,
        prewarm_requested: bool,
    ) -> Result<Self> {
        let runtime_exe = cfg
            .resolved_runtime_exe()
            .context("could not locate running Legend-FAC executable")?;
        let game_exe = cfg
            .valid_game_exe()
            .context("Title executable not set or missing — choose game_scarlett_master.exe on the PLAY tab")?;
        let game_dir = game_exe
            .parent()
            .map(Path::to_path_buf)
            .unwrap_or_else(|| PathBuf::from("."));

        let working_dir = cfg.resolved_runtime_root();
        let data_dir = cfg.resolved_data_dir();
        let cache_dir = cfg.resolved_cache_dir();
        let logs_dir = cfg.resolved_logs_dir();
        let pipelines_dir = cfg.resolved_pipelines_dir(&gfx.pipeline_cache_dir);
        let cache_stats = inspect_cache(&cache_dir.join("shaders"), &pipelines_dir);

        let mut args = vec![
            "run".to_owned(),
            game_exe.to_string_lossy().into_owned(),
            "--execute".to_owned(),
            "--console".to_owned(),
            cfg.console.cli_arg().to_owned(),
        ];

        if let Some(mb) = cfg.card_budget.megabytes() {
            args.push("--card-budget".to_owned());
            args.push(mb.to_string());
        }

        let mut envs = vec![
            ("LARP_DATA_DIR".to_owned(), data_dir.to_string_lossy().into_owned()),
            ("LARP_CACHE_DIR".to_owned(), cache_dir.to_string_lossy().into_owned()),
            ("LARP_DISPLAY_MODE".to_owned(), cfg.display_mode.cli_arg().to_owned()),
        ];

        if let Some(dlss_dir) = cfg.resolved_dlss_dir() {
            envs.push(("LARP_DLSS_PATH".to_owned(), dlss_dir.to_string_lossy().into_owned()));
        }

        let fps_cap = cfg.frame_rate_cap.trim();
        if !fps_cap.is_empty() && !fps_cap.eq_ignore_ascii_case("default") {
            envs.push(("LARP_FRAME_RATE".to_owned(), fps_cap.to_owned()));
        }

        let eff_max_dim = cfg.max_texture_dim.effective_dim(vram_gib);
        if eff_max_dim != 0 {
            envs.push(("LARP_MAX_TEXTURE_DIM".to_owned(), eff_max_dim.to_string()));
        }

        if cfg.card_times_diag {
            envs.push(("LARP_CARD_TIMES".to_owned(), "1".to_owned()));
        }

        let show_cold_intro = should_show_cold_intro(&cache_stats, prewarm_requested);
        let needs_shader_prewarm = prewarm_requested || cache_stats.needs_shader_prewarm();

        Ok(Self {
            runtime_exe,
            game_dir,
            working_dir,
            logs_dir,
            args,
            envs,
            needs_shader_prewarm,
            show_cold_intro,
        })
    }

    /// Spawns `LegendRun.exe prewarm <game_dir>` with piped stdout for live C64 progress.
    pub fn spawn_prewarm(&self) -> Result<Child> {
        let mut cmd = Command::new(&self.runtime_exe);
        cmd.arg("prewarm")
            .arg(&self.game_dir)
            .current_dir(&self.working_dir)
            .stdout(Stdio::piped())
            .stderr(Stdio::null());

        for (k, v) in &self.envs {
            cmd.env(k, v);
        }

        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            const CREATE_NO_WINDOW: u32 = 0x0800_0000;
            cmd.creation_flags(CREATE_NO_WINDOW);
        }

        cmd.spawn()
            .with_context(|| format!("starting {} prewarm", self.runtime_exe.display()))
    }

    /// Spawns a fresh `Legend.exe run ...` child process writing directly to `<logs_dir>/play.log`
    /// so engine execution has zero GUI/OpenGL state and never hits broken pipes on launcher exit.
    pub fn spawn(&self) -> Result<(Child, PathBuf)> {
        fs::create_dir_all(&self.logs_dir)
            .with_context(|| format!("creating logs dir {}", self.logs_dir.display()))?;
        let log_path = self.logs_dir.join("play.log");
        let log_stdout = File::create(&log_path)
            .with_context(|| format!("creating {}", log_path.display()))?;
        let log_stderr = log_stdout
            .try_clone()
            .context("cloning play.log handle for stderr")?;

        let mut cmd = Command::new(&self.runtime_exe);
        cmd.args(&self.args)
            .current_dir(&self.working_dir)
            .stdout(Stdio::from(log_stdout))
            .stderr(Stdio::from(log_stderr));

        for (k, v) in &self.envs {
            cmd.env(k, v);
        }

        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            const CREATE_NO_WINDOW: u32 = 0x0800_0000;
            cmd.creation_flags(CREATE_NO_WINDOW);
        }

        let child = cmd
            .spawn()
            .with_context(|| format!("starting {}", self.runtime_exe.display()))?;
        Ok((child, log_path))
    }
}

/// Runs the post-GUI launch handoff:
/// - Warm cache: spawns `LegendRun.exe run ...` directly with 0 ms delay (no C64 intro).
/// - Cold cache: opens the native Win32-GDI 50-Hz C64 Intro FIRST, pre-translates all
///   RDNA 2 shaders into `LARP_CACHE_DIR/shaders` with live progress if needed, then
///   hands off straight into `LegendRun.exe run ...` and closes the intro the instant
///   the title window opens.
pub fn execute_handoff(plan: LaunchPlan) -> Result<()> {
    if !plan.show_cold_intro {
        // Warm cache: zero delay, zero intro popup, exit launcher immediately.
        let _ = plan.spawn()?;
        return Ok(());
    }

    let initial_msg = if plan.needs_shader_prewarm {
        "COLD CACHE DETECTED  PRE-COMPILING RDNA 2 SHADERS TO DXIL  ESC TO CANCEL"
    } else {
        "WARMING DIRECT3D 12 PIPELINES  LAUNCHING TITLE ENGINE"
    };
    let handle = IntroHandle::new(initial_msg);
    let monitor_handle = handle.clone();

    let worker = std::thread::spawn(move || {
        // Stage 1: Cold shader cache -> pre-translate all shaders BEFORE launching the game!
        if plan.needs_shader_prewarm {
            monitor_handle.set_sub_hud("SCANNING SHADER ARCHIVE...");
            monitor_handle.set_progress_permille(1);
            let Ok(mut prewarm) = plan.spawn_prewarm() else {
                monitor_handle.request_close();
                return;
            };
            let cancel_handle = monitor_handle.clone();
            let stdout = prewarm.stdout.take();

            // Read live PREWARM progress lines on a reader thread while polling cancel/exit.
            let reader_handle = monitor_handle.clone();
            let reader_thread = stdout.map(|out| {
                std::thread::spawn(move || {
                    let mut reader = BufReader::new(out);
                    let mut line = String::new();
                    while let Ok(n) = reader.read_line(&mut line) {
                        if n == 0 || reader_handle.is_closed() {
                            break;
                        }
                        if let Some(upd) = parse_prewarm_line(&line) {
                            if let Some(s) = upd.scroller {
                                reader_handle.set_status(s);
                            }
                            if let Some(sub) = upd.sub_hud {
                                reader_handle.set_sub_hud(sub);
                            }
                            if let Some(p) = upd.progress_permille {
                                reader_handle.advance_progress_permille(p);
                            }
                        }
                        line.clear();
                    }
                })
            });

            let mut prewarm_ok = false;
            loop {
                if cancel_handle.is_closed() {
                    let _ = prewarm.kill();
                    let _ = prewarm.wait();
                    if let Some(t) = reader_thread {
                        let _ = t.join();
                    }
                    return;
                }
                match prewarm.try_wait() {
                    Ok(Some(status)) => {
                        prewarm_ok = status.success();
                        break;
                    }
                    Ok(None) => std::thread::sleep(Duration::from_millis(40)),
                    Err(_) => break,
                }
            }
            if let Some(t) = reader_thread {
                let _ = t.join();
            }
            if cancel_handle.is_closed() || !prewarm_ok {
                monitor_handle.request_close();
                return;
            }
        }

        // Stage 2: Launch the game engine and close the C64 intro the instant the game window opens.
        monitor_handle.set_sub_hud("STARTING GAME ENGINE  5 PCT");
        monitor_handle.set_progress_permille(50);
        let Ok((mut child, log_path)) = plan.spawn() else {
            monitor_handle.request_close();
            return;
        };
        let pid = child.id();
        let mut file_offset = 0u64;
        while !monitor_handle.is_closed() {
            if let Ok(mut f) = File::open(&log_path)
                && f.seek(SeekFrom::Start(file_offset)).is_ok()
            {
                let mut reader = BufReader::new(f);
                let mut line = String::new();
                while let Ok(n) = reader.read_line(&mut line) {
                    if n == 0 {
                        break;
                    }
                    file_offset = file_offset.saturating_add(n as u64);
                    if let Some(status) = status_from_log_line(&line) {
                        monitor_handle.set_status(status);
                    }
                    if let Some((sub_hud, permille)) = boot_progress_from_log_line(&line) {
                        monitor_handle.set_sub_hud(sub_hud);
                        monitor_handle.advance_progress_permille(permille);
                    }
                    line.clear();
                }
            }

            if process_has_visible_window(pid) {
                monitor_handle.request_close();
                break;
            }

            if let Ok(Some(_status)) = child.try_wait() {
                monitor_handle.request_close();
                break;
            }

            std::thread::sleep(Duration::from_millis(50));
        }
    });

    let hud = c64_hud_title();
    let res = run_native_gdi_window(&handle, &hud, false);
    handle.request_close();
    let _ = worker.join();
    res
}

/// Validates that a selected title path looks like a Windows executable without touching it.
pub fn validate_game_exe_readonly(path: &Path) -> Result<()> {
    if !path.is_file() {
        bail!("file does not exist: {}", path.display());
    }
    if !path
        .extension()
        .is_some_and(|e| e.eq_ignore_ascii_case("exe"))
    {
        bail!("expected a .exe title executable: {}", path.display());
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::{CardBudget, ConsoleProfile};

    #[test]
    fn launch_plan_builds_expected_args_env_and_warm_vs_cold_policy() {
        let base = std::env::temp_dir().join(format!("legend-launch-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        let larp_dir = base.join("bin");
        let game_dir = base.join("game");
        let cache_dir = base.join("cache");
        let data_dir = base.join("data");
        fs::create_dir_all(&larp_dir).unwrap();
        fs::create_dir_all(&game_dir).unwrap();
        fs::create_dir_all(cache_dir.join("shaders")).unwrap();
        fs::create_dir_all(cache_dir.join("pipelines")).unwrap();
        fs::create_dir_all(&data_dir).unwrap();

        let fake_game = game_dir.join("game_scarlett_master.exe");
        fs::write(&fake_game, b"MZ").unwrap();

        let cfg = LauncherConfig {
            game_exe: fake_game.to_string_lossy().into_owned(),
            data_dir: data_dir.to_string_lossy().into_owned(),
            cache_dir: cache_dir.to_string_lossy().into_owned(),
            console: ConsoleProfile::SeriesS,
            frame_rate_cap: "120".to_owned(),
            card_budget: CardBudget::FixedMb(8192),
            card_times_diag: true,
            ..LauncherConfig::default()
        };
        let gfx = GraphicsSettings::default();

        // Empty cache => cold => show_cold_intro == true & needs_shader_prewarm == true.
        // Simulated 8 GB GPU (e.g. RTX 3060 8 GB) with default Auto -> LARP_MAX_TEXTURE_DIM=1024.
        let plan_cold = LaunchPlan::build(&cfg, &gfx, 8.0, false).unwrap();
        assert!(plan_cold.show_cold_intro);
        assert!(plan_cold.needs_shader_prewarm);
        assert!(plan_cold.args.contains(&"--execute".to_owned()));
        assert!(plan_cold.args.contains(&"series-s".to_owned()));
        assert!(plan_cold.args.contains(&"--card-budget".to_owned()));
        assert!(
            plan_cold
                .envs
                .iter()
                .any(|(k, v)| k == "LARP_MAX_TEXTURE_DIM" && v == "1024"),
            "8 GB GPU must auto-enable 1024 px Low-VRAM mip cap: {:?}",
            plan_cold.envs
        );
        assert!(plan_cold.args.contains(&"8192".to_owned()));
        assert!(plan_cold.envs.iter().any(|(k, v)| k == "LARP_FRAME_RATE" && v == "120"));
        assert!(plan_cold.envs.iter().any(|(k, v)| k == "LARP_CARD_TIMES" && v == "1"));
        assert!(plan_cold.envs.iter().any(|(k, v)| k == "LARP_DISPLAY_MODE" && v == "borderless"));

        // Populate warm cache => show_cold_intro == false & needs_shader_prewarm == false!
        fs::write(cache_dir.join("shaders").join("s1.dxil"), b"dxil").unwrap();
        fs::write(cache_dir.join("pipelines").join("created-pipelines.bin"), b"VICPSOS1").unwrap();
        // Simulated 16 GB GPU (e.g. RTX 4080) with default Auto -> no cap (full quality).
        let plan_warm = LaunchPlan::build(&cfg, &gfx, 16.0, false).unwrap();
        assert!(!plan_warm.show_cold_intro);
        assert!(!plan_warm.needs_shader_prewarm);
        assert!(
            !plan_warm.envs.iter().any(|(k, _)| k == "LARP_MAX_TEXTURE_DIM"),
            "16 GB GPU must stay full quality (no cap): {:?}",
            plan_warm.envs
        );

        let _ = fs::remove_dir_all(&base);
    }
}
