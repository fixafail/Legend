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
    IntroHandle, process_has_visible_window, run_native_gdi_window, should_show_cold_intro,
    status_from_log_line,
};
use crate::config::{LauncherConfig, c64_hud_title};
use crate::settings_ini::GraphicsSettings;
use crate::system_probe::inspect_cache;

/// Everything needed to execute `larp.exe` cleanly.
#[derive(Debug, Clone)]
pub struct LaunchPlan {
    pub larp_exe: PathBuf,
    pub working_dir: PathBuf,
    pub logs_dir: PathBuf,
    pub args: Vec<String>,
    pub envs: Vec<(String, String)>,
    pub show_cold_intro: bool,
}

impl LaunchPlan {
    /// Builds a validated `LaunchPlan` from the current launcher and graphics settings.
    pub fn build(
        cfg: &LauncherConfig,
        gfx: &GraphicsSettings,
        prewarm_requested: bool,
    ) -> Result<Self> {
        let larp_exe = cfg
            .resolved_larp_exe()
            .context("larp.exe not found — place legend-launcher.exe beside larp.exe or set its path in System & Cache")?;
        let game_exe = cfg
            .valid_game_exe()
            .context("Title executable not set or missing — choose game_scarlett_master.exe on the PLAY tab")?;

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
        ];

        if let Some(dlss_dir) = cfg.resolved_dlss_dir() {
            envs.push(("LARP_DLSS_PATH".to_owned(), dlss_dir.to_string_lossy().into_owned()));
        }

        let fps_cap = cfg.frame_rate_cap.trim();
        if !fps_cap.is_empty() && !fps_cap.eq_ignore_ascii_case("default") {
            envs.push(("LARP_FRAME_RATE".to_owned(), fps_cap.to_owned()));
        }

        if cfg.card_times_diag {
            envs.push(("LARP_CARD_TIMES".to_owned(), "1".to_owned()));
        }

        let show_cold_intro = should_show_cold_intro(&cache_stats, prewarm_requested);

        Ok(Self {
            larp_exe,
            working_dir,
            logs_dir,
            args,
            envs,
            show_cold_intro,
        })
    }

    /// Spawns `larp.exe`, writing stdout and stderr directly to `<logs_dir>/play.log`
    /// so `larp.exe` never hits broken pipes after the launcher exits.
    pub fn spawn(&self) -> Result<(Child, PathBuf)> {
        fs::create_dir_all(&self.logs_dir)
            .with_context(|| format!("creating logs dir {}", self.logs_dir.display()))?;
        let log_path = self.logs_dir.join("play.log");
        let log_stdout = File::create(&log_path)
            .with_context(|| format!("creating {}", log_path.display()))?;
        let log_stderr = log_stdout
            .try_clone()
            .context("cloning play.log handle for stderr")?;

        let mut cmd = Command::new(&self.larp_exe);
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
            .with_context(|| format!("starting {}", self.larp_exe.display()))?;
        Ok((child, log_path))
    }
}

/// Runs the post-GUI cold-cache handoff: spawns `larp.exe`, shows the native
/// Win32 GDI C64 Intro ONLY while `larp.exe` initializes / compiles pipelines,
/// and closes the intro the instant the title window opens or `larp.exe` exits.
pub fn execute_handoff(plan: LaunchPlan) -> Result<()> {
    let (mut child, log_path) = plan.spawn()?;
    if !plan.show_cold_intro {
        // Warm cache: zero delay, zero intro popup, exit launcher immediately.
        return Ok(());
    }

    let pid = child.id();
    let handle = IntroHandle::new(
        "COLD CACHE DETECTED  TRANSLATING RDNA 2 SHADERS AND BUILDING D3D12 PIPELINES  ZERO WAIT HANDOFF",
    );

    let monitor_handle = handle.clone();
    let monitor_log = log_path.clone();
    let monitor = std::thread::spawn(move || {
        let mut file_offset = 0u64;
        while !monitor_handle.is_closed() {
            // Tail play.log read-only for real startup milestones.
            if let Ok(mut f) = File::open(&monitor_log)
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
                    line.clear();
                }
            }

            // Close immediately the instant the game window is visible.
            if process_has_visible_window(pid) {
                monitor_handle.request_close();
                break;
            }

            // Close immediately if larp.exe exited early.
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
    let _ = monitor.join();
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

        let fake_larp = larp_dir.join("larp.exe");
        let fake_game = game_dir.join("game_scarlett_master.exe");
        fs::write(&fake_larp, b"MZ").unwrap();
        fs::write(&fake_game, b"MZ").unwrap();

        let cfg = LauncherConfig {
            game_exe: fake_game.to_string_lossy().into_owned(),
            larp_exe: fake_larp.to_string_lossy().into_owned(),
            data_dir: data_dir.to_string_lossy().into_owned(),
            cache_dir: cache_dir.to_string_lossy().into_owned(),
            console: ConsoleProfile::SeriesS,
            frame_rate_cap: "120".to_owned(),
            card_budget: CardBudget::FixedMb(8192),
            card_times_diag: true,
            ..LauncherConfig::default()
        };
        let gfx = GraphicsSettings::default();

        // Empty cache => cold => show_cold_intro == true.
        let plan_cold = LaunchPlan::build(&cfg, &gfx, false).unwrap();
        assert!(plan_cold.show_cold_intro);
        assert!(plan_cold.args.contains(&"--execute".to_owned()));
        assert!(plan_cold.args.contains(&"series-s".to_owned()));
        assert!(plan_cold.args.contains(&"--card-budget".to_owned()));
        assert!(plan_cold.args.contains(&"8192".to_owned()));
        assert!(plan_cold.envs.iter().any(|(k, v)| k == "LARP_FRAME_RATE" && v == "120"));
        assert!(plan_cold.envs.iter().any(|(k, v)| k == "LARP_CARD_TIMES" && v == "1"));

        // Populate warm cache => show_cold_intro == false!
        fs::write(cache_dir.join("shaders").join("s1.dxil"), b"dxil").unwrap();
        fs::write(cache_dir.join("pipelines").join("created-pipelines.bin"), b"VICPSOS1").unwrap();
        let plan_warm = LaunchPlan::build(&cfg, &gfx, false).unwrap();
        assert!(!plan_warm.show_cold_intro);

        let _ = fs::remove_dir_all(&base);
    }
}
