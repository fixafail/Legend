// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Launching `larp.exe` cleanly with strict zero-artificial-wait policy:
//!
//! - Warm cache (`shaders/` populated AND `created-pipelines.bin` present):
//!   spawns `larp.exe` directly with 0 ms delay and exits the launcher immediately.
//! - Cold cache (first-time shader/pipeline work): spawns `larp.exe` writing
//!   directly to `logs/play.log`, closes the egui window, and opens the
//!   lightweight Win32 GDI C64 prestart intro ONLY until the game window
//!   appears (or `larp.exe` exits), then exits cleanly so 0 MB stays resident.

use std::fs::{self, File};
use std::io::{BufRead, BufReader, Seek, SeekFrom};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::time::Duration;

use anyhow::{Context, Result, bail};
use larp_gpu::adapter::{EXIT_UNSUPPORTED_GPU, PROBE_FAILED, REFUSAL, SUPPORT};

use crate::c64_intro::{
    IntroHandle, boot_progress_from_log_line, parse_prewarm_line, process_has_visible_window,
    run_native_gdi_window, should_show_cold_intro, status_from_log_line,
};
use crate::config::{DlssFgBackend, LauncherConfig, c64_hud_title};
use crate::ray_reconstruction::VARIABLE as RR_VARIABLE;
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
    /// `ray_reconstruction` is [`crate::ray_reconstruction::wanted`].
    pub fn build(
        cfg: &LauncherConfig,
        gfx: &GraphicsSettings,
        vram_gib: f64,
        hags_enabled: bool,
        ray_reconstruction: bool,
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
        let cache_dir = cfg.checked_cache_dir()?;
        let logs_dir = cfg.resolved_logs_dir();
        let pipelines_dir = working_dir.join(cfg.resolved_pipelines_dir(&gfx.pipeline_cache_dir));
        cfg.check_cache_path(&pipelines_dir)?;
        let cache_stats = inspect_cache(&cache_dir.join("shaders"), &pipelines_dir);

        let mut args = vec![
            "run".to_owned(),
            game_exe.to_string_lossy().into_owned(),
            "--execute".to_owned(),
            "--console".to_owned(),
            cfg.console.cli_arg().to_owned(),
        ];
        // Legend[FAC] (FiXaFAiL): a small-card Series X request also owns
        // the pool and mip decision, even over an old numeric menu budget.
        if cfg.original_on_small_card && (0.0..10.0).contains(&vram_gib) && vram_gib > 0.0 {
            args.extend(["--stream-budget".to_owned(), "title".to_owned()]);
        }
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

        if let Some(preset) = cfg.dlss_preset.env_value() {
            envs.push(("LARP_DLSS_PRESET".to_owned(), preset.to_owned()));
        }

        let streamline_dir = cfg.resolved_streamline_dir();
        append_fg_backend_envs(
            &mut envs,
            cfg.dlss_fg_backend,
            &gfx.frame_generation,
            &gfx.frame_generator,
            streamline_dir.as_deref(),
            hags_enabled,
        );

        append_tearing_env(&mut envs, cfg.allow_tearing, &gfx.frame_generation);
        if cfg.hdr10 {
            let range = crate::config::PAPER_WHITE_RANGE;
            let nits = cfg.hdr_paper_white_nits.clamp(*range.start(), *range.end());
            envs.push(("LARP_HDR".to_owned(), "1".to_owned()));
            envs.push(("LARP_HDR_PAPER_WHITE".to_owned(), nits.to_string()));
        }
        if cfg.disable_dof {
            envs.push(("LARP_DISABLE_DOF".to_owned(), "1".to_owned()));
        }
        if cfg.skip_game_intro {
            envs.push(("LARP_SKIP_INTRO".to_owned(), "1".to_owned()));
        }
        if ray_reconstruction {
            envs.push((RR_VARIABLE.to_owned(), "on".to_owned()));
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

    /// Adds [`Self::envs`] to the launcher's own environment, which the game inherits. But for the
    /// Ray Reconstruction switch: it is the launcher's word, so one set outside does not turn it on
    /// where the switch is off or the library is missing. (A start without the launcher takes it.)
    fn give_environment(&self, cmd: &mut Command) {
        cmd.env_remove(RR_VARIABLE);
        for (k, v) in &self.envs {
            cmd.env(k, v);
        }
    }

    /// Spawns `Legend-FAC.exe prewarm <game_dir>` with piped stdout for live C64 progress
    /// and stderr captured to `<logs_dir>/prewarm.log` (or the name [`rotate_log`] gives it) so
    /// startup/GPU errors are never lost. Where that log cannot be made, nothing is started and the
    /// error says why.
    pub fn spawn_prewarm(&self) -> Result<(Child, PathBuf)> {
        fs::create_dir_all(&self.logs_dir)
            .with_context(|| format!("creating logs dir {}", self.logs_dir.display()))?;
        let (err_file, prewarm_log) = rotate_log(&self.logs_dir.join("prewarm.log"))?;

        let mut cmd = Command::new(&self.runtime_exe);
        cmd.arg("prewarm")
            .arg(&self.game_dir)
            .current_dir(&self.working_dir)
            .stdout(Stdio::piped())
            .stderr(Stdio::from(err_file));

        self.give_environment(&mut cmd);

        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            const CREATE_NO_WINDOW: u32 = 0x0800_0000;
            cmd.creation_flags(CREATE_NO_WINDOW);
        }

        let child = cmd
            .spawn()
            .with_context(|| format!("starting {} prewarm", self.runtime_exe.display()))?;
        Ok((child, prewarm_log))
    }

    /// Spawns a fresh `Legend.exe run ...` child process writing directly to `<logs_dir>/play.log`
    /// (or the name [`rotate_log`] gives it) so engine execution has zero GUI/OpenGL state and never
    /// hits broken pipes on launcher exit. Where that log cannot be made, the game is not started
    /// and the error says why.
    pub fn spawn(&self) -> Result<(Child, PathBuf)> {
        fs::create_dir_all(&self.logs_dir)
            .with_context(|| format!("creating logs dir {}", self.logs_dir.display()))?;
        let (log_stdout, log_path) = rotate_log(&self.logs_dir.join("play.log"))?;
        let log_stderr = log_stdout
            .try_clone()
            .context("cloning play.log handle for stderr")?;

        let mut cmd = Command::new(&self.runtime_exe);
        cmd.args(&self.args)
            .current_dir(&self.working_dir)
            .stdout(Stdio::from(log_stdout))
            .stderr(Stdio::from(log_stderr));

        self.give_environment(&mut cmd);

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

/// Keeps the log of the run before this one as `<stem>.prev.log` (in place of an older one), so
/// that starting again after a crash does not take its log away. An empty log is not kept: it would
/// only push out one that says something. Returns this run's log, made and open for writing, and
/// where it lies: `path`, or, where the one before could not be kept, a name of this run's own
/// beside it (`<stem>.<ms>-<n>.log`), so that the only copy of the log before is not written over.
/// That one is made only where no file has its name yet: another start's log of that name is not
/// written over either. Where this run's log cannot be made, the error says why, and the caller
/// starts nothing. Of the logs with a name of their own only the newest [`OWN_LOGS_KEPT`] are kept.
fn rotate_log(path: &Path) -> Result<(File, PathBuf)> {
    rotate_log_with(path, |from, to| fs::rename(from, to), |from, to| fs::copy(from, to).map(drop))
}

/// How many of the logs [`rotate_log`] gave a run's own name are kept beside one: the newest.
const OWN_LOGS_KEPT: usize = 3;

/// How many names [`create_first_free`] tries for one file before it gives up.
const FREE_NAMES_TRIED: u32 = 1000;

fn rotate_log_with(
    path: &Path,
    rename: impl FnMut(&Path, &Path) -> std::io::Result<()>,
    copy: impl FnMut(&Path, &Path) -> std::io::Result<()>,
) -> Result<(File, PathBuf)> {
    prune_own_logs(path, OWN_LOGS_KEPT);
    if keep_previous_log(path, rename, copy) {
        let file = File::create(path).with_context(|| format!("creating {}", path.display()))?;
        return Ok((file, path.to_owned()));
    }
    let stamp = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map_or(0, |d| d.as_millis());
    own_log(path, stamp)
}

/// Whether this run may write its log at `path`: nothing is there to keep, or the log there is
/// kept as `<stem>.prev.log` now.
fn keep_previous_log(
    path: &Path,
    mut rename: impl FnMut(&Path, &Path) -> std::io::Result<()>,
    mut copy: impl FnMut(&Path, &Path) -> std::io::Result<()>,
) -> bool {
    if !fs::metadata(path).is_ok_and(|m| m.is_file() && m.len() > 0) {
        return true;
    }
    let previous = path.with_extension("prev.log");
    if rename(path, &previous).is_ok() {
        return true;
    }
    // A log still open elsewhere cannot be renamed, but copied: into a file this start makes for
    // itself, so that a file with such a name there before (another launcher's copy, say) is
    // neither written over nor removed. The copy only takes the place of the older one once it is
    // whole; where it does not, only this start's own file is removed.
    let pid = std::process::id();
    let Ok((file, part)) = create_first_free(|n| path.with_extension(format!("prev.log.{pid}-{n}.part"))) else {
        return false;
    };
    drop(file);
    if copy(path, &part).and_then(|()| rename(&part, &previous)).is_ok() {
        return true;
    }
    let _ = fs::remove_file(&part);
    false
}

/// This run's log under a name of its own beside `path`, `<stem>.<stamp>-<n>.log` with the first
/// `n` no file has yet.
fn own_log(path: &Path, stamp: u128) -> Result<(File, PathBuf)> {
    create_first_free(|n| path.with_extension(format!("{stamp}-{n}.log")))
        .with_context(|| format!("creating a log of its own beside {}", path.display()))
}

/// Makes the first file `name(0)`, `name(1)`, … that is not there yet, open for writing: a file
/// that is there already is neither opened nor written over, also where another process makes it
/// at the same time. Ends with the first error other than the name being taken.
fn create_first_free(name: impl Fn(u32) -> PathBuf) -> std::io::Result<(File, PathBuf)> {
    for n in 0..FREE_NAMES_TRIED {
        let path = name(n);
        match fs::OpenOptions::new().write(true).create_new(true).open(&path) {
            Ok(file) => return Ok((file, path)),
            Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => {}
            Err(e) => return Err(e),
        }
    }
    Err(std::io::Error::new(
        std::io::ErrorKind::AlreadyExists,
        format!("{FREE_NAMES_TRIED} names taken, up to {}", name(FREE_NAMES_TRIED - 1).display()),
    ))
}

/// Removes all but the newest `keep` of the logs [`rotate_log_with`] gave a run's own name beside
/// `path`. Where the folder cannot be listed nothing is removed, and a log that cannot be removed
/// (its game still writes it) is left for a later start: either only delays the cleanup.
fn prune_own_logs(path: &Path, keep: usize) {
    let (Some(dir), Some(stem)) = (path.parent(), path.file_stem().and_then(|s| s.to_str())) else {
        return;
    };
    let Ok(entries) = fs::read_dir(dir) else {
        return;
    };
    let mut own: Vec<((u128, u32), PathBuf)> = entries
        .filter_map(|entry| {
            let found = entry.ok()?.path();
            let order = own_log_order(stem, found.file_name()?.to_str()?)?;
            Some((order, found))
        })
        .collect();
    own.sort_unstable_by_key(|(order, _)| std::cmp::Reverse(*order));
    for (_, old) in own.into_iter().skip(keep) {
        let _ = fs::remove_file(old);
    }
}

/// Where `name` is a log [`rotate_log_with`] gave a run's own name beside `<stem>.log`, the time
/// and the number it was named with.
fn own_log_order(stem: &str, name: &str) -> Option<(u128, u32)> {
    let (stamp, n) = name.strip_prefix(stem)?.strip_prefix('.')?.strip_suffix(".log")?.split_once('-')?;
    let digits = |s: &str| !s.is_empty() && s.bytes().all(|b| b.is_ascii_digit());
    if !(digits(stamp) && digits(n)) {
        return None;
    }
    Some((stamp.parse().ok()?, n.parse().ok()?))
}

/// Whether `settings.ini`'s `frame_generation` asks for generated frames
/// (`2x`..`6x`); `off`, `default` (the layer's default: off) and empty do not.
pub fn frame_generation_active(frame_generation: &str) -> bool {
    let fg = frame_generation.trim().to_ascii_lowercase();
    !matches!(fg.as_str(), "" | "off" | "0" | "default")
}

/// How the swap chain will present for this launch, for the UI.
pub fn presentation_label(allow_tearing: bool, frame_generation: &str) -> &'static str {
    if frame_generation_active(frame_generation) {
        "Tearing Allowed (Frame Generation)"
    } else if allow_tearing {
        "Allow Tearing (Low Latency · VRR)"
    } else {
        "Tear-Free"
    }
}

/// Tear-Free is the launcher's default: it passes the runtime's existing
/// `LARP_NO_TEARING=1`, so `larp-gpu::host` makes the swap chain without
/// `DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING` and its interval-0 presents are held to
/// the screen's refresh (and borderless stays in DWM composed flip).
///
/// Never with frame generation: NVIDIA DLSS-G (Streamline) requires v-sync off
/// and the DLSS-G / FSR FG / MVFG pacers time their interval-0 presents
/// themselves, so FG runs keep the runtime default (tearing allowed where the
/// system supports it). `allow_tearing` (the explicit "Allow Tearing" switch)
/// keeps that default for every run — it is also what G-SYNC / FreeSync need,
/// because a present without `ALLOW_TEARING` is held to the fixed refresh.
fn append_tearing_env(envs: &mut Vec<(String, String)>, allow_tearing: bool, frame_generation: &str) {
    if allow_tearing || frame_generation_active(frame_generation) {
        return;
    }
    envs.push(("LARP_NO_TEARING".to_owned(), "1".to_owned()));
}

/// Appends `LARP_FG_BACKEND` (and `LARP_STREAMLINE_DIR` when available) only
/// when DLSS Frame Generation is active, so non-FG runs retain the faster
/// 3-buffer non-proxied swapchain while DLSS-G runs automatically use NVIDIA's
/// official Streamline SDK when both Streamline DLLs and Windows HAGS are enabled.
fn append_fg_backend_envs(
    envs: &mut Vec<(String, String)>,
    backend: DlssFgBackend,
    frame_generation: &str,
    frame_generator: &str,
    streamline_dir: Option<&Path>,
    hags_enabled: bool,
) {
    if !frame_generation_active(frame_generation) {
        return;
    }
    let generator = frame_generator.trim().to_ascii_lowercase();
    let dlss_fg_selected = matches!(generator.as_str(), "" | "default" | "dlss");
    if !dlss_fg_selected {
        return;
    }
    match backend {
        DlssFgBackend::Auto => {
            if hags_enabled
                && let Some(dir) = streamline_dir
            {
                envs.push(("LARP_FG_BACKEND".to_owned(), "streamline".to_owned()));
                envs.push(("LARP_STREAMLINE_DIR".to_owned(), dir.to_string_lossy().into_owned()));
            }
        }
        DlssFgBackend::Streamline => {
            envs.push(("LARP_FG_BACKEND".to_owned(), "streamline".to_owned()));
            if let Some(dir) = streamline_dir {
                envs.push(("LARP_STREAMLINE_DIR".to_owned(), dir.to_string_lossy().into_owned()));
            }
        }
        DlssFgBackend::Ngx => {
            envs.push(("LARP_FG_BACKEND".to_owned(), "ngx".to_owned()));
        }
    }
}

/// Strips ANSI SGR escape sequences (`\x1b[...m`) from log lines for clean native dialogs.
fn strip_ansi(input: &str) -> String {
    let mut out = String::with_capacity(input.len());
    let mut chars = input.chars().peekable();
    while let Some(ch) = chars.next() {
        if ch == '\x1b' && chars.peek() == Some(&'[') {
            chars.next();
            for c in chars.by_ref() {
                if c.is_ascii_alphabetic() {
                    break;
                }
            }
        } else {
            out.push(ch);
        }
    }
    out
}

/// Extracts the most relevant failure message from `prewarm.log` or `play.log`.
fn extract_log_error_summary(log_path: &Path) -> Option<String> {
    let raw = fs::read_to_string(log_path).ok()?;
    let cleaned: Vec<String> = raw
        .lines()
        .map(|l| strip_ansi(l).trim().to_owned())
        .filter(|l| !l.is_empty())
        .collect();
    if cleaned.is_empty() {
        return None;
    }
    // A later generic failure line must not hide the per-adapter diagnoses.
    if let Some((prefix, detail)) = cleaned.iter().rev().find_map(|line| {
        [REFUSAL, PROBE_FAILED].into_iter().find_map(|prefix| line.split_once(prefix).map(|p| (prefix, p.1)))
    }) {
        // Old logs can still end in a retired troubleshooting URL.
        let detail = detail.split("https://").next().unwrap_or(detail).trim_end();
        return Some(format!("{prefix}{detail}"));
    }
    let priority = cleaned.iter().rev().find(|l| {
        let low = l.to_ascii_lowercase();
        low.contains("unsupported gpu")
            || low.contains("enhanced barriers")
            || low.contains("error:")
            || low.contains(" error ")
            || low.contains("panicked")
            || low.contains("failed")
    });
    if let Some(line) = priority {
        return Some(line.clone());
    }
    let tail_start = cleaned.len().saturating_sub(3);
    Some(cleaned[tail_start..].join("\n"))
}

/// Formats a user-facing error dialog body for a failed prewarm or early engine exit.
fn format_launch_failure(stage: &str, exit_code: Option<i32>, log_path: &Path) -> String {
    let detail = extract_log_error_summary(log_path)
        .unwrap_or_else(|| "No diagnostic output was written to the log.".to_owned());
    let code_str = exit_code.map_or_else(|| "unknown".to_owned(), |c| c.to_string());
    let title = format!("Legend failed during {stage} (exit code {code_str}).");
    if let Some(reason) = detail.strip_prefix(PROBE_FAILED) {
        return format!(
            "{title}\n\nD3D12 could not verify all adapters.\n{}\n\n\
             Check the graphics driver and Agility SDK, then rescan.\n{SUPPORT}\n\nFull log\n{}",
            reason.replace(" | ", "\n\n"),
            log_path.display(),
        );
    }
    if exit_code == Some(EXIT_UNSUPPORTED_GPU) || detail.to_ascii_lowercase().contains("unsupported gpu") {
        let adapters = detail.strip_prefix(REFUSAL).unwrap_or(&detail).replace(" | ", "\n\n");
        return format!(
            "{title}\n\nD3D12 hardware check\n{adapters}\n\n{}\n\n{SUPPORT}\n\nFull log\n{}",
            crate::system_probe::GPU_HELP,
            log_path.display(),
        );
    }
    format!(
        "{title}\n\nDetails:\n{detail}\n\n\
         Check that D3D12\\D3D12Core.dll (Agility SDK 1.620) is present beside Legend-FAC.exe \
         and your GPU driver is up to date.\n\nFull log:\n{}",
        log_path.display()
    )
}

/// Displays a native Windows error dialog so GUI launches never fail silently.
#[cfg(windows)]
pub fn show_error_dialog(title: &str, message: &str) {
    use windows_sys::Win32::UI::WindowsAndMessaging::{
        MB_ICONERROR, MB_OK, MB_SETFOREGROUND, MessageBoxW,
    };

    let title_w: Vec<u16> = title.encode_utf16().chain(std::iter::once(0)).collect();
    let msg_w: Vec<u16> = message.encode_utf16().chain(std::iter::once(0)).collect();
    // SAFETY: Null-terminated UTF-16 buffers valid for the duration of `MessageBoxW`.
    unsafe {
        MessageBoxW(
            std::ptr::null_mut(),
            msg_w.as_ptr(),
            title_w.as_ptr(),
            MB_OK | MB_ICONERROR | MB_SETFOREGROUND,
        );
    }
}

#[cfg(not(windows))]
pub fn show_error_dialog(title: &str, message: &str) {
    eprintln!("{title}: {message}");
}

/// Runs the post-GUI launch handoff:
/// - Warm cache: spawns `Legend-FAC.exe run ...` directly with 0 ms delay (no C64 intro),
///   briefly watches for an immediate crash/unsupported-GPU exit so errors are never silent.
/// - Cold cache: opens the native Win32-GDI C64 Intro FIRST, pre-translates all
///   RDNA 2 shaders into `LARP_CACHE_DIR/shaders` with live progress if needed, then
///   hands off straight into `Legend-FAC.exe run ...` and closes the intro the instant
///   the title window opens. Any non-cancelled failure shows a clear native error dialog.
pub fn execute_handoff(plan: LaunchPlan) -> Result<()> {
    if !plan.show_cold_intro {
        // Warm cache: zero delay, zero intro popup; briefly watch for immediate early crash.
        let (mut child, log_path) = plan.spawn()?;
        let pid = child.id();
        for _ in 0..50 {
            if process_has_visible_window(pid) {
                return Ok(());
            }
            if let Ok(Some(status)) = child.try_wait() {
                if !status.success() {
                    let body = format_launch_failure("engine startup", status.code(), &log_path);
                    show_error_dialog("Legend — Launch Failed", &body);
                }
                return Ok(());
            }
            std::thread::sleep(Duration::from_millis(50));
        }
        return Ok(());
    }

    let initial_msg = if plan.needs_shader_prewarm {
        "COLD CACHE DETECTED  PRE-COMPILING RDNA 2 SHADERS TO DXIL  ESC TO CANCEL"
    } else {
        "WARMING DIRECT3D 12 PIPELINES  LAUNCHING TITLE ENGINE"
    };
    let handle = IntroHandle::new(initial_msg);
    let monitor_handle = handle.clone();
    let failure_msg: std::sync::Arc<std::sync::Mutex<Option<String>>> =
        std::sync::Arc::new(std::sync::Mutex::new(None));
    let worker_failure = failure_msg.clone();

    let worker = std::thread::spawn(move || {
        // Stage 1: Cold shader cache -> pre-translate all shaders BEFORE launching the game!
        if plan.needs_shader_prewarm {
            monitor_handle.set_sub_hud("SCANNING SHADER ARCHIVE...");
            monitor_handle.set_progress_permille(1);
            let (mut prewarm, prewarm_log) = match plan.spawn_prewarm() {
                Ok(pair) => pair,
                Err(e) => {
                    if let Ok(mut slot) = worker_failure.lock() {
                        *slot = Some(format!("Could not start shader prewarm:\n{e:#}"));
                    }
                    monitor_handle.request_close();
                    return;
                }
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

            let mut prewarm_exit: Option<std::process::ExitStatus> = None;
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
                        prewarm_exit = Some(status);
                        break;
                    }
                    Ok(None) => std::thread::sleep(Duration::from_millis(40)),
                    Err(_) => break,
                }
            }
            if let Some(t) = reader_thread {
                let _ = t.join();
            }
            if cancel_handle.is_closed() {
                return;
            }
            let prewarm_ok = prewarm_exit.is_some_and(|s| s.success());
            if !prewarm_ok {
                let code = prewarm_exit.and_then(|s| s.code());
                if let Ok(mut slot) = worker_failure.lock() {
                    *slot = Some(format_launch_failure("shader prewarm", code, &prewarm_log));
                }
                monitor_handle.request_close();
                return;
            }
        }

        // Stage 2: Launch the game engine and close the C64 intro the instant the game window opens.
        monitor_handle.set_sub_hud("STARTING GAME ENGINE  5 PCT");
        monitor_handle.set_progress_permille(50);
        let (mut child, log_path) = match plan.spawn() {
            Ok(pair) => pair,
            Err(e) => {
                if let Ok(mut slot) = worker_failure.lock() {
                    *slot = Some(format!("Could not start Legend game engine:\n{e:#}"));
                }
                monitor_handle.request_close();
                return;
            }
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

            if let Ok(Some(status)) = child.try_wait() {
                if !status.success() {
                    let body = format_launch_failure("engine startup", status.code(), &log_path);
                    if let Ok(mut slot) = worker_failure.lock() {
                        *slot = Some(body);
                    }
                }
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
    if let Ok(mut slot) = failure_msg.lock()
        && let Some(msg) = slot.take()
    {
        show_error_dialog("Legend — Launch Failed", &msg);
    }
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
    use std::io::Write;

    #[test]
    fn the_log_of_the_run_before_is_kept() {
        let dir = std::env::temp_dir().join(format!("legend-rotate-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let (log, previous) = (dir.join("play.log"), dir.join("play.prev.log"));
        let start = |text: &str| {
            let (mut file, to) = rotate_log(&log).unwrap();
            file.write_all(text.as_bytes()).unwrap();
            to
        };
        start("first run: crashed");
        assert!(!previous.exists(), "nothing before the first run");
        start("second run");
        assert_eq!(fs::read_to_string(&previous).unwrap(), "first run: crashed");
        assert_eq!(fs::read_to_string(&log).unwrap(), "second run");
        // One generation: the second run's takes the first's place.
        start("");
        assert_eq!(fs::read_to_string(&previous).unwrap(), "second run");
        // A run that wrote nothing pushes nothing out.
        start("fourth run");
        assert_eq!(fs::read_to_string(&previous).unwrap(), "second run");
        // A log that cannot be kept does not stop the start, nor is it written over: this run's
        // log gets a name of its own.
        fs::remove_file(&previous).unwrap();
        fs::create_dir(&previous).unwrap();
        let own = start("fifth run");
        assert_ne!(own, log);
        assert_eq!(fs::read_to_string(&own).unwrap(), "fifth run");
        assert_eq!(fs::read_to_string(&log).unwrap(), "fourth run");
        assert_ne!(rotate_log(&log).unwrap().1, own, "the next one gets another");
        fs::remove_dir(&previous).unwrap();

        // The log is still open elsewhere, so it is copied; a copy that breaks off neither takes
        // the place of the one kept before nor lets this run's log write over the only copy.
        fs::write(&previous, "kept before").unwrap();
        let locked = |_: &Path, _: &Path| Err(std::io::Error::from(std::io::ErrorKind::PermissionDenied));
        let broken_copy = |from: &Path, to: &Path| {
            fs::write(to, &fs::read(from)?[..3])?;
            Err(std::io::Error::other("disk full"))
        };
        let (_, to) = rotate_log_with(&log, locked, broken_copy).unwrap();
        assert_ne!(to, log);
        assert_eq!(fs::read_to_string(&previous).unwrap(), "kept before");
        assert_eq!(fs::read_to_string(&log).unwrap(), "fourth run");
        assert_eq!(parts(&dir), Vec::<String>::new());
        // A copy that works takes its place.
        let mut renames = 0;
        let locked_once = |from: &Path, to: &Path| {
            renames += 1;
            if renames == 1 { Err(std::io::Error::from(std::io::ErrorKind::PermissionDenied)) } else { fs::rename(from, to) }
        };
        let (_, to) = rotate_log_with(&log, locked_once, |from, to| fs::copy(from, to).map(drop)).unwrap();
        assert_eq!(to, log);
        assert_eq!(fs::read_to_string(&previous).unwrap(), "fourth run");
        assert_eq!(parts(&dir), Vec::<String>::new());
        fs::remove_dir_all(&dir).unwrap();
    }

    /// The names of the `.part` files in `dir`.
    fn parts(dir: &Path) -> Vec<String> {
        let mut names: Vec<String> = fs::read_dir(dir)
            .unwrap()
            .map(|entry| entry.unwrap().file_name().to_string_lossy().into_owned())
            .filter(|name| name.ends_with(".part"))
            .collect();
        names.sort();
        names
    }

    /// A start writes over and removes no file it did not make: the copy of a log still open
    /// elsewhere goes to a file of its own, so a file with such a name there before (another
    /// launcher's copy, say, or one under the name all starts used before) stays as it is, whether
    /// the copy works or not; and a log of the run's own name is made under the next name no file
    /// has yet, so another start's log of that name stays too.
    #[test]
    fn a_start_writes_over_and_removes_no_file_it_did_not_make() {
        let dir = std::env::temp_dir().join(format!("legend-rotate-others-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let (log, previous) = (dir.join("play.log"), dir.join("play.prev.log"));
        fs::write(&log, "run before").unwrap();
        fs::write(&previous, "kept before").unwrap();
        let theirs = [
            dir.join("play.prev.log.part"),
            dir.join(format!("play.prev.log.{}-0.part", std::process::id())),
        ];
        for path in &theirs {
            fs::write(path, "another launcher's copy").unwrap();
        }
        let left_alone = |what: &str| {
            for path in &theirs {
                assert_eq!(fs::read_to_string(path).unwrap(), "another launcher's copy", "{what}: {}", path.display());
            }
        };
        let locked = |_: &Path, _: &Path| Err(std::io::Error::from(std::io::ErrorKind::PermissionDenied));

        let mut copied_to = Vec::new();
        let broken_copy = |from: &Path, to: &Path| {
            copied_to.push(to.to_owned());
            fs::write(to, &fs::read(from)?[..3])?;
            Err(std::io::Error::other("disk full"))
        };
        let (_, own) = rotate_log_with(&log, locked, broken_copy).unwrap();
        assert_ne!(own, log);
        assert_eq!(copied_to.len(), 1);
        assert!(!theirs.contains(&copied_to[0]), "{}", copied_to[0].display());
        assert!(!copied_to[0].exists(), "its own copy is removed");
        left_alone("a copy that breaks off");
        assert_eq!(fs::read_to_string(&previous).unwrap(), "kept before");

        let mut renames = 0;
        let locked_once = |from: &Path, to: &Path| {
            renames += 1;
            if renames == 1 { Err(std::io::Error::from(std::io::ErrorKind::PermissionDenied)) } else { fs::rename(from, to) }
        };
        let (_, to) = rotate_log_with(&log, locked_once, |from, to| fs::copy(from, to).map(drop)).unwrap();
        assert_eq!(to, log);
        assert_eq!(fs::read_to_string(&previous).unwrap(), "run before");
        left_alone("a copy that works");
        assert_eq!(parts(&dir).len(), theirs.len());

        // Another start took the name this run's own log would have had.
        let stamp = 170_000_000_000;
        let taken = log.with_extension(format!("{stamp}-0.log"));
        fs::write(&taken, "another start's log").unwrap();
        let (_, own) = own_log(&log, stamp).unwrap();
        assert_eq!(own, log.with_extension(format!("{stamp}-1.log")));
        assert_eq!(own_log(&log, stamp).unwrap().1, log.with_extension(format!("{stamp}-2.log")));
        assert_eq!(fs::read_to_string(&taken).unwrap(), "another start's log");
        // Where none can be made, it says why.
        let nowhere = dir.join("missing").join("play.log");
        assert!(own_log(&nowhere, stamp).is_err());
        fs::remove_dir_all(&dir).unwrap();
    }

    /// Of the logs runs got a name of their own for, a start keeps only the newest few, and leaves
    /// every other file alone.
    #[test]
    fn only_the_newest_logs_with_a_name_of_their_own_are_kept() {
        let dir = std::env::temp_dir().join(format!("legend-own-logs-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let log = dir.join("play.log");
        fs::write(&log, "still open elsewhere").unwrap();
        let own: Vec<PathBuf> = (0..5).map(|n| dir.join(format!("play.17000000000{n}-0.log"))).collect();
        let others = ["play.prev.log", "prewarm.170000000000-0.log", "play.x-0.log", "play.1-.log", "play.1-2.txt"]
            .map(|name| dir.join(name));
        for path in own.iter().chain(&others) {
            fs::write(path, "").unwrap();
        }
        let locked = |_: &Path, _: &Path| Err(std::io::Error::from(std::io::ErrorKind::PermissionDenied));
        let (_, to) = rotate_log_with(&log, locked, locked).unwrap();
        assert!(own_log_order("play", &to.file_name().unwrap().to_string_lossy()).is_some(), "{}", to.display());
        let kept: Vec<bool> = own.iter().map(|path| path.exists()).collect();
        assert_eq!(kept, [false, false, true, true, true]);
        assert!(others.iter().all(|path| path.exists()));
        assert_eq!(fs::read_to_string(&log).unwrap(), "still open elsewhere");
        fs::remove_dir_all(&dir).unwrap();
    }

    // Exercise current_exe(), the picker and the real launch plan without changing
    // process-wide environment variables or touching a user's cache.
    #[test]
    fn portable_cache_inside_title_and_direct_install_fallback() {
        let exe = std::env::current_exe().unwrap();
        if exe.file_name().unwrap() != "Legend-FAC.exe" {
            for (nested, renamed) in [(true, false), (false, false), (false, true)] {
                let base = std::env::temp_dir().join(format!("legend-port-{}-{nested}-{renamed}", std::process::id()));
                fs::create_dir(&base).unwrap();
                let game = base.join("title");
                let port = if nested { game.join("Ports/Legend-FAC") } else { game.clone() };
                let cache = port.join("cache");
                fs::create_dir_all(game.join("assets")).unwrap();
                if renamed {
                    fs::write(game.join("alternate.exe"), b"MZ").unwrap();
                } else {
                    // Existing directories must not bypass direct-install protection.
                    fs::create_dir_all(port.join("data")).unwrap();
                    fs::create_dir_all(port.join("logs")).unwrap();
                    fs::write(port.join("legend-launcher.json"), br#"{"frame_rate_cap":"90"}"#).unwrap();
                    fs::create_dir_all(cache.join("shaders")).unwrap();
                    fs::create_dir_all(cache.join("pipelines")).unwrap();
                    fs::write(cache.join("shaders/a.dxil"), b"dxil").unwrap();
                    fs::write(cache.join("pipelines/created-pipelines.bin"), b"VICPSOS1").unwrap();
                    fs::write(game.join("game_scarlett_master.exe"), b"MZ").unwrap();
                }
                let copy = port.join("Legend-FAC.exe");
                fs::copy(&exe, &copy).unwrap();
                let child = Command::new(copy)
                    .args(["--exact", "launcher::tests::portable_cache_inside_title_and_direct_install_fallback"])
                    .current_dir(&game)
                    .env("LOCALAPPDATA", base.join("local"))
                    .env_remove("LARP_CACHE_DIR")
                    .env_remove("LARP_DATA_DIR")
                    .env_remove("LARP_PIPELINE_CACHE_DIR")
                    .env_remove("LARP_DLSS_PATH")
                    .output().unwrap();
                fs::remove_dir_all(&base).unwrap();
                let stdout = String::from_utf8_lossy(&child.stdout);
                assert!(child.status.success() && stdout.contains("1 passed"), "nested={nested}: {stdout}");
            }
            return;
        }

        let game = std::env::current_dir().unwrap();
        let port = exe.parent().unwrap();
        let nested = port != game;
        let local = PathBuf::from(std::env::var_os("LOCALAPPDATA").unwrap());
        let storage = if nested { port.to_owned() } else { local.join("Legend") };
        let expected = storage.join("cache");
        assert_eq!(game.parent().unwrap().join("local"), local);
        // A folder's own time tells of a probe in it, also of one that deleted its file.
        let time = |path: &Path| fs::metadata(path).unwrap().modified().unwrap();
        let untouched = time(&game);
        let mut cfg = if game.join("alternate.exe").exists() {
            // No marker, only the configured game path identifies this directory.
            LauncherConfig { game_exe: game.join("alternate.exe").display().to_string(), ..LauncherConfig::default() }
        } else {
            let (mut cfg, config_path, found) = LauncherConfig::load_with_status();
            assert!(found && cfg.frame_rate_cap == "90");
            assert_eq!(config_path, storage.join("legend-launcher.json"));
            cfg.game_exe = game.join("game_scarlett_master.exe").display().to_string();
            cfg
        };
        let check_launch = |cfg: &LauncherConfig| {
            assert_eq!(cfg.resolved_cache_dir(), expected);
            assert_eq!(cfg.checked_cache_dir().unwrap(), expected);
            let plan = LaunchPlan::build(cfg, &GraphicsSettings::default(), 16.0, false, false, false).unwrap();
            assert!(plan.envs.iter().any(|(k, v)| k == "LARP_CACHE_DIR" && Path::new(v) == expected));
            assert_eq!(cfg.resolved_data_dir(), storage.join("data"));
            assert!(plan.envs.iter().any(|(k, v)| k == "LARP_DATA_DIR" && Path::new(v) == storage.join("data")));
            assert_eq!(plan.logs_dir, storage.join("logs"));
            assert_eq!(plan.needs_shader_prewarm, !nested);
        };
        check_launch(&cfg);
        for bad in [&game, game.parent().unwrap(), &game.join("assets"), &game.join("Ports")] {
            assert!(cfg.choose_cache(Some(bad)).is_err(), "{}", bad.display());
        }
        let assets = GraphicsSettings {
            pipeline_cache_dir: game.join("assets").display().to_string(),
            ..GraphicsSettings::default()
        };
        assert!(LaunchPlan::build(&cfg, &assets, 16.0, false, false, false).is_err());
        assert_eq!(cfg.choose_cache(Some(&port.join("cache"))).is_ok(), nested);
        cfg.choose_cache(Some(&local.join("ssd"))).unwrap();
        cfg.choose_cache(None).unwrap();
        check_launch(&cfg);
        assert_eq!(time(&game), untouched);

        // NVIDIA's files go to the user's profile, from a Legend in the title's folder as from one in a
        // folder in there, and the game is told so. In the whole title nothing is made or changed.
        fn tree(dir: &Path, time: &dyn Fn(&Path) -> std::time::SystemTime, out: &mut Vec<(PathBuf, std::time::SystemTime)>) {
            out.push((dir.to_owned(), time(dir)));
            for path in fs::read_dir(dir).unwrap().map(|e| e.unwrap().path()) {
                if path.is_dir() { tree(&path, time, out) } else { out.push((path.clone(), time(&path))) }
            }
        }
        let whole = || {
            let mut out = Vec::new();
            tree(&game, &time, &mut out);
            out.sort();
            out
        };
        let before = whole();
        let own = local.join("Legend").join("dlss");
        let install = |folder: &Path| {
            let sr = &crate::dlss_install::SUPER_RESOLUTION;
            crate::dlss_install::Work::default()
                .install(&[sr], folder, |f| cfg.outside_title(f, "dlss"), |_, _| anyhow::bail!("offline"))
        };
        for inside in [port.join("dlss"), port.join("streamline"), game.join("dlss")] {
            let step = format!("{:?}", install(&inside));
            assert!(step.contains("outside the game assets") && !inside.exists(), "{step}");
        }
        assert_eq!((cfg.dlss_target(), own.exists()), (own.clone(), false));
        let step = format!("{:?}", install(&own));
        assert!(step.contains("offline") && own.is_dir(), "allowed, probed and locked: {step}");
        assert_eq!(fs::read_dir(&own).unwrap().count(), 0);
        assert_eq!(cfg.resolved_dlss_dir(), Some(own.clone()));
        let plan = LaunchPlan::build(&cfg, &GraphicsSettings::default(), 16.0, false, false, false).unwrap();
        assert!(plan.envs.iter().any(|(k, v)| k == "LARP_DLSS_PATH" && Path::new(v) == own));
        // The look at the launch probes Legend's own folder, which in a folder of its own it may.
        let seen = whole();
        let changed: Vec<_> = seen.iter().filter(|entry| !before.contains(entry)).map(|(path, _)| path.clone()).collect();
        assert_eq!((seen.len(), changed.iter().all(|path| nested && path == port)), (before.len(), true), "{changed:?}");
        // And the folder's time does tell.
        crate::updater::probe_dir_writable(&game).unwrap();
        assert_ne!(time(&game), untouched);
    }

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
        let plan_cold = LaunchPlan::build(&cfg, &gfx, 8.0, false, false, false).unwrap();
        assert!(plan_cold.show_cold_intro);
        assert!(!plan_cold.args.iter().any(|a| a == "--stream-budget"));
        let original = LauncherConfig {
            original_on_small_card: true, console: ConsoleProfile::SeriesX,
            max_texture_dim: crate::config::MaxTextureDim::Off, ..cfg.clone()
        };
        let plan = LaunchPlan::build(&original, &gfx, 8.0, false, false, false).unwrap();
        assert!(plan.args.windows(2).any(|a| a == ["--stream-budget", "title"]));
        assert!(plan.args.windows(2).any(|a| a == ["--console", "series-x"]));
        assert!(!plan.envs.iter().any(|(k, _)| k == "LARP_MAX_TEXTURE_DIM"));
        let invalid = LauncherConfig { cache_dir: game_dir.display().to_string(), ..cfg.clone() };
        assert!(LaunchPlan::build(&invalid, &gfx, 8.0, false, false, false).is_err());
        assert!(!plan_cold.envs.iter().any(|(k, _)| k.starts_with("LARP_HDR") || k.starts_with("LARP_RR") || k == "LARP_SKIP_INTRO" || k == "LARP_DISABLE_DOF"));
        let opted_in = LauncherConfig {
            hdr10: true,
            hdr_paper_white_nits: 240,
            skip_game_intro: true,
            disable_dof: true,
            ray_reconstruction: true,
            dlss_path: base.join("dlss").to_string_lossy().into_owned(),
            ..cfg.clone()
        };
        // Where Ray Reconstruction is not to run, the game is not told so by somebody else either.
        let given = |plan: &LaunchPlan| {
            let mut cmd = Command::new("game.exe");
            cmd.env("LARP_RR", "on");
            plan.give_environment(&mut cmd);
            cmd.get_envs().find(|(k, _)| *k == "LARP_RR").unwrap().1.map(|v| v.to_string_lossy().into_owned())
        };
        let plan = LaunchPlan::build(&opted_in, &gfx, 8.0, false, false, false).unwrap();
        assert!(!plan.envs.iter().any(|(k, _)| k == "LARP_RR"));
        assert_eq!(given(&plan), None);
        let plan = LaunchPlan::build(&opted_in, &gfx, 8.0, false, true, false).unwrap();
        assert_eq!(given(&plan).as_deref(), Some("on"));
        assert!(plan.show_cold_intro);
        for (key, value) in [("LARP_HDR", "1"), ("LARP_HDR_PAPER_WHITE", "240"), ("LARP_SKIP_INTRO", "1"), ("LARP_DISABLE_DOF", "1"), ("LARP_RR", "on")] {
            assert!(plan.envs.iter().any(|(k, v)| k == key && v == value));
        }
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
        let plan_warm = LaunchPlan::build(&cfg, &gfx, 16.0, true, false, false).unwrap();
        assert!(!plan_warm.show_cold_intro);
        assert!(!plan_warm.needs_shader_prewarm);
        assert!(
            !plan_warm.envs.iter().any(|(k, _)| k == "LARP_MAX_TEXTURE_DIM"),
            "16 GB GPU must stay full quality (no cap): {:?}",
            plan_warm.envs
        );

        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn launch_failure_summary_strips_ansi_and_explains_unsupported_gpu() {
        let log_path = std::env::temp_dir().join(format!(
            "legend-prewarm-err-test-{}.log",
            std::process::id()
        ));
        fs::write(
            &log_path,
            "\x1b[2m2026-12-11T16:00:00Z\x1b[0m \x1b[32mINFO\x1b[0m host device: selected adapter\n\
             \x1b[2m2026-12-11T16:00:00Z\x1b[0m \x1b[31mERROR\x1b[0m larp_gpu::host: host device: unsupported GPU: Intel UHD Graphics (128 MiB VRAM, driver 1.2.3.4) — SV_Barycentrics=false | Intel Arc A-Series (8192 MiB VRAM, driver 5.6.7.8) — SV_Barycentrics=false\n\
             ERROR shader prewarm failed\n",
        )
        .unwrap();

        let summary = extract_log_error_summary(&log_path).expect("summary parsed");
        assert!(!summary.contains('\x1b'), "ANSI codes stripped: {summary:?}");
        assert!(summary.contains("SV_Barycentrics"), "{summary}");

        let body = format_launch_failure("shader prewarm", Some(EXIT_UNSUPPORTED_GPU), &log_path);
        assert!(body.contains("exit code 78"), "{body}");
        assert!(body.contains("SV_Barycentrics"), "{body}");
        assert!(body.contains("Intel Arc A-Series"), "{body}");
        assert!(body.contains("Intel UHD Graphics (128 MiB VRAM, driver 1.2.3.4)"), "{body}");
        assert!(body.contains("dedicated GPU") && body.contains("Windows Settings"), "{body}");
        assert!(body.contains("github.com/fixafail/Legend") && body.contains("https://fluxer.fixafail.dev/"));
        assert!(!body.contains("github.com/larpcity/"));
        fs::write(&log_path, format!("{REFUSAL}SV_Barycentrics missing. https://github.com/larpcity/old")).unwrap();
        let legacy = format_launch_failure("engine startup", Some(EXIT_UNSUPPORTED_GPU), &log_path);
        assert!(legacy.contains("SV_Barycentrics") && !legacy.contains("github.com/larpcity/"));
        fs::write(&log_path, format!("{PROBE_FAILED}GPU X — DXR query failed")).unwrap();
        let probe = format_launch_failure("engine startup", Some(1), &log_path);
        assert!(probe.contains("GPU X") && probe.contains("could not verify") && !probe.contains("unsupported"));

        let _ = fs::remove_file(&log_path);
    }

    #[test]
    fn tear_free_is_the_default_but_never_touches_frame_generation_runs() {
        let no_tearing = |envs: &[(String, String)]| envs.iter().any(|(k, v)| k == "LARP_NO_TEARING" && v == "1");

        // Default config: Tear-Free for a plain (non-FG) run.
        assert!(!LauncherConfig::default().allow_tearing, "Tear-Free must be the default");
        for fg in ["off", "default", "", " OFF "] {
            let mut envs = Vec::new();
            append_tearing_env(&mut envs, false, fg);
            assert!(no_tearing(&envs), "fg={fg:?} must run tear-free: {envs:?}");
        }

        // Any frame generation keeps the runtime's ALLOW_TEARING (DLSS-G needs v-sync off;
        // FSR FG / MVFG pacers present at interval 0 themselves).
        for fg in ["2x", "3x", "4x", "6x"] {
            let mut envs = Vec::new();
            append_tearing_env(&mut envs, false, fg);
            assert!(envs.is_empty(), "fg={fg} must keep tearing allowed: {envs:?}");
        }

        // Explicit Allow Tearing switch: never forces LARP_NO_TEARING.
        let mut envs = Vec::new();
        append_tearing_env(&mut envs, true, "off");
        assert!(envs.is_empty(), "{envs:?}");

        assert_eq!(presentation_label(false, "off"), "Tear-Free");
        assert_eq!(presentation_label(true, "off"), "Allow Tearing (Low Latency · VRR)");
        assert_eq!(presentation_label(false, "3x"), "Tearing Allowed (Frame Generation)");
    }

    #[test]
    fn launch_plan_carries_tear_free_and_allow_tearing_choices() {
        let base = std::env::temp_dir().join(format!("legend-tearing-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        let game_dir = base.join("game");
        fs::create_dir_all(&game_dir).unwrap();
        let fake_game = game_dir.join("game_scarlett_master.exe");
        fs::write(&fake_game, b"MZ").unwrap();
        let cfg = LauncherConfig {
            game_exe: fake_game.to_string_lossy().into_owned(),
            data_dir: base.join("data").to_string_lossy().into_owned(),
            cache_dir: base.join("cache").to_string_lossy().into_owned(),
            ..LauncherConfig::default()
        };
        let has = |plan: &LaunchPlan| plan.envs.iter().any(|(k, _)| k == "LARP_NO_TEARING");

        let plain = LaunchPlan::build(&cfg, &GraphicsSettings::default(), 16.0, true, false, false).unwrap();
        assert!(has(&plain), "default launch must be tear-free: {:?}", plain.envs);

        let fg = GraphicsSettings { frame_generation: "2x".to_owned(), ..GraphicsSettings::default() };
        let fg_plan = LaunchPlan::build(&cfg, &fg, 16.0, true, false, false).unwrap();
        assert!(!has(&fg_plan), "FG launch keeps ALLOW_TEARING: {:?}", fg_plan.envs);

        let tearing = LauncherConfig { allow_tearing: true, ..cfg };
        let tear_plan = LaunchPlan::build(&tearing, &GraphicsSettings::default(), 16.0, true, false, false).unwrap();
        assert!(!has(&tear_plan), "Allow Tearing must not pass LARP_NO_TEARING: {:?}", tear_plan.envs);

        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn fg_backend_env_uses_streamline_only_when_dlss_fg_is_active_and_present() {
        let sl = Path::new(r"C:\Legend\streamline");

        // FG off -> never wrap swapchain in Streamline proxy (keeps 3-buffer non-FG).
        let mut envs = Vec::new();
        append_fg_backend_envs(&mut envs, DlssFgBackend::Auto, "off", "default", Some(sl), true);
        assert!(envs.is_empty(), "FG off must not inject Streamline: {envs:?}");

        // FG 2x + Auto + Streamline present + HAGS ON -> official Streamline backend.
        let mut envs = Vec::new();
        append_fg_backend_envs(&mut envs, DlssFgBackend::Auto, "2x", "default", Some(sl), true);
        assert!(envs.iter().any(|(k, v)| k == "LARP_FG_BACKEND" && v == "streamline"));
        assert!(envs.iter().any(|(k, v)| k == "LARP_STREAMLINE_DIR" && v == r"C:\Legend\streamline"));

        // RTX 50 MFG 3x / 4x are FG too -> same official Streamline transport.
        for fg in ["3x", "4x"] {
            let mut envs = Vec::new();
            append_fg_backend_envs(&mut envs, DlssFgBackend::Auto, fg, "dlss", Some(sl), true);
            assert!(envs.iter().any(|(k, v)| k == "LARP_FG_BACKEND" && v == "streamline"), "{fg}: {envs:?}");
        }

        // FG 2x + Auto + Streamline present + HAGS OFF -> clean Direct NGX fallback (no HAGS error spam).
        let mut envs = Vec::new();
        append_fg_backend_envs(&mut envs, DlssFgBackend::Auto, "2x", "default", Some(sl), false);
        assert!(envs.is_empty(), "HAGS off in Auto must fall back to ngx: {envs:?}");

        // FG 2x + FSR selected -> do not activate Streamline.
        let mut envs = Vec::new();
        append_fg_backend_envs(&mut envs, DlssFgBackend::Auto, "2x", "fsr", Some(sl), true);
        assert!(envs.is_empty(), "FSR FG must not activate Streamline: {envs:?}");

        // FG 2x + Auto + no Streamline -> fall back cleanly to built-in direct NGX.
        let mut envs = Vec::new();
        append_fg_backend_envs(&mut envs, DlssFgBackend::Auto, "2x", "dlss", None, true);
        assert!(envs.is_empty(), "missing Streamline should leave default ngx: {envs:?}");

        // Explicit Ngx override forces ngx even when Streamline + HAGS are ready.
        let mut envs = Vec::new();
        append_fg_backend_envs(&mut envs, DlssFgBackend::Ngx, "2x", "dlss", Some(sl), true);
        assert_eq!(envs, vec![("LARP_FG_BACKEND".to_owned(), "ngx".to_owned())]);
    }
}
