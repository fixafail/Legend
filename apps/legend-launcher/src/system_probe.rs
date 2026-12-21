// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Hardware, runtime DLL, Agility SDK, and shader/pipeline cache inspection.
//!
//! Shares the runtime's hardware selection policy. Temporary D3D12 devices
//! are made and released on a thread of their own ([`AdapterProbe`]).

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use anyhow::{Context, Result, bail};

use crate::config::LauncherConfig;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum GpuVendor {
    Nvidia,
    Amd,
    Intel,
    #[default]
    Unknown,
}

impl GpuVendor {
    pub const fn from_pci_id(id: u32) -> Self {
        match id {
            0x10DE => Self::Nvidia,
            0x1002 | 0x1022 => Self::Amd,
            0x8086 => Self::Intel,
            _ => Self::Unknown,
        }
    }
}

/// NVIDIA GPU generation, from the DXGI adapter name.
///
/// Mirrors `larp_gpu::mfg::classify_adapter_description` (crate-private there),
/// which the runtime uses for its Multi Frame Generation policy; the unit test
/// below carries the same cases so both stay in step.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NvidiaArch {
    Blackwell,
    Ada,
    AmpereTuring,
    Other,
}

pub fn classify_nvidia_arch(name: &str) -> NvidiaArch {
    let upper = name.to_ascii_uppercase();
    let has_ada = upper
        .split(|c: char| !c.is_ascii_alphanumeric())
        .any(|w| w == "ADA");
    if has_ada || upper.contains("L40") || (upper.contains("RTX 40") && !upper.contains("QUADRO")) {
        NvidiaArch::Ada
    } else if (upper.contains("RTX 50") && !upper.contains("QUADRO")) || upper.contains("BLACKWELL") {
        NvidiaArch::Blackwell
    } else if upper.contains("RTX 30")
        || upper.contains("RTX 20")
        || upper.contains("RTX A")
        || upper.contains("QUADRO RTX")
        || upper.contains("TITAN RTX")
    {
        NvidiaArch::AmpereTuring
    } else {
        NvidiaArch::Other
    }
}

#[derive(Debug, Clone, Default)]
pub struct CacheStats {
    pub shaders_dir: PathBuf,
    pub shaders_bytes: u64,
    pub shaders_files: u64,
    pub has_prewarm_stamp: bool,
    pub pipelines_dir: PathBuf,
    pub pipelines_bytes: u64,
    pub pipelines_files: u64,
    pub has_created_pipelines_bin: bool,
}

impl CacheStats {
    pub fn total_bytes(&self) -> u64 {
        self.shaders_bytes.saturating_add(self.pipelines_bytes)
    }

    /// Cache is warm when shaders have been prewarmed for this exact build (or
    /// both shaders and `created-pipelines.bin` are already present).
    pub fn is_warm(&self) -> bool {
        (self.has_prewarm_stamp && self.shaders_files > 0)
            || (self.shaders_files > 0 && self.has_created_pipelines_bin)
    }

    /// True when the full offline shader prewarm should run inside the C64 intro
    /// before starting the game engine.
    pub fn needs_shader_prewarm(&self) -> bool {
        !self.has_prewarm_stamp && !self.is_warm()
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HeapAction {
    Ready,
    Offer,
    Block,
}

#[derive(Debug, Clone, Default)]
pub struct HardwareProbe {
    pub gpu_name: String,
    pub gpu_warning: Option<String>,
    pub gpu_vendor: GpuVendor,
    pub vram_bytes: u64,
    pub ram_bytes: u64,
    pub os_build: u32,
    pub monitor_width: u32,
    pub monitor_height: u32,
    pub monitor_hz: u32,
    /// `None` = non-NVIDIA or NVAPI unavailable; `Some(None)` = NVIDIA default 512 MiB;
    /// `Some(Some(mb))` = configured NVIDIA DRS shader heap in MiB.
    pub nvidia_shader_heap_mb: Option<Option<u32>>,
    /// True when `nv-profile --mb 2048 --current-only` targets the running executable's effective DRS profile.
    pub nvidia_heap_can_install: bool,
    pub agility_sdk_version: Option<u32>,
    pub dlss_present: bool,
    pub dlss_fg_present: bool,
    /// `nvngx_dlssd.dll` (Ray Reconstruction) where the game looks for it. Legend never ships it.
    pub dlss_rr_present: bool,
    pub streamline_present: bool,
    /// Whether Hardware-Accelerated GPU Scheduling (HAGS) runs on the selected card,
    /// which NVIDIA Streamline DLSS-G strictly requires on Windows 10/11. `None` where
    /// neither the graphics kernel nor the registry says.
    pub hags: Option<bool>,
    pub fsr_present: bool,
    pub cache: CacheStats,
}

impl HardwareProbe {
    /// A check that came to no result at all: `why` stands where a card's failure would, and
    /// nothing else was read.
    pub fn without_result(why: String) -> Self {
        Self { gpu_warning: Some(why), ..Self::default() }
    }

    pub fn vram_gib(&self) -> f64 {
        self.vram_bytes as f64 / (1024.0 * 1024.0 * 1024.0)
    }

    pub fn ram_gib(&self) -> f64 {
        self.ram_bytes as f64 / (1024.0 * 1024.0 * 1024.0)
    }

    /// True on <= 8 GB VRAM GPUs where Series S + 1080p + 1-level-down textures prevent OOM/device-lost.
    pub fn is_low_vram_gpu(&self) -> bool {
        self.vram_bytes > 0 && self.vram_gib() < 10.0
    }

    /// True on 20+ GB VRAM GPUs (e.g. RTX 4090 / 5090 / RX 7900 XTX) capable of 4K Series X safely.
    pub fn is_ultra_vram_gpu(&self) -> bool {
        self.vram_gib() >= 19.5
    }

    /// The NVIDIA generation; `Other` for every card that is no RTX, whoever made it.
    pub fn nvidia_arch(&self) -> NvidiaArch {
        if self.gpu_vendor == GpuVendor::Nvidia { classify_nvidia_arch(&self.gpu_name) } else { NvidiaArch::Other }
    }

    /// True on NVIDIA RTX 50 (Blackwell), whose DLSS Frame Generation natively
    /// generates up to 3 frames per rendered frame (4x) without any patching.
    pub fn is_nvidia_blackwell(&self) -> bool {
        self.nvidia_arch() == NvidiaArch::Blackwell
    }

    /// A conflicting application profile prevents a safe write, not detection.
    pub fn needs_nvidia_shader_heap_fix(&self) -> bool {
        self.gpu_vendor == GpuVendor::Nvidia && larp::small_nvidia_heap(self.nvidia_shader_heap_mb)
    }

    /// Keep a known risk latched across a cancelled repair or a transient NVAPI failure.
    /// On a machine without NVAPI, an unknown first reading alone is not a diagnosis.
    pub fn heap_action(&self, pending: bool) -> HeapAction {
        if self.needs_nvidia_shader_heap_fix() {
            if self.nvidia_heap_can_install {
                HeapAction::Offer
            } else {
                HeapAction::Block
            }
        } else if pending && self.nvidia_shader_heap_mb.is_none()
            && matches!(self.gpu_vendor, GpuVendor::Nvidia | GpuVendor::Unknown)
        {
            HeapAction::Block
        } else {
            HeapAction::Ready
        }
    }

    pub fn verified_heap_repair(&self) -> bool {
        self.gpu_vendor == GpuVendor::Nvidia
            && self.gpu_warning.is_none()
            && self.nvidia_heap_can_install
            && matches!(self.nvidia_shader_heap_mb, Some(Some(mb)) if mb >= 2048)
    }

    /// Short human-readable label for the NVIDIA shader heap LED pill (only on NVIDIA GPUs).
    pub fn nvidia_shader_heap_label(&self) -> Option<String> {
        if self.gpu_vendor != GpuVendor::Nvidia {
            return None;
        }
        match self.nvidia_shader_heap_mb {
            Some(Some(mb)) => Some(format!("{mb} MiB")),
            Some(None) => Some("512 MiB".to_owned()),
            None => None,
        }
    }

    /// Windows 10 (build < 22000) inbox D3D12 lacks Enhanced Barriers (`D3D12_OPTIONS12`),
    /// so `D3D12\D3D12Core.dll` (Agility SDK 1.620+) is strictly required beside `Legend-FAC.exe`.
    pub fn missing_win10_agility_sdk(&self) -> bool {
        self.os_build > 0 && self.os_build < 22_000 && self.agility_sdk_version.is_none()
    }

    pub fn short_gpu_label(&self) -> String {
        if self.gpu_name.is_empty() {
            "GPU Unknown".to_owned()
        } else {
            let trimmed = self
                .gpu_name
                .replace("NVIDIA GeForce ", "")
                .replace("AMD Radeon ", "")
                .replace("Intel(R) ", "");
            format!("{trimmed} ({:.1} GB)", self.vram_gib())
        }
    }
}

/// What the look at the graphics cards found: the slow part of a hardware check. It makes a D3D12
/// device on every card, and a driver can take seconds over that (one maps its whole shader cache
/// file then), so it is done on a thread of its own, at the start and on a rescan only.
/// [`inspect_system`] reads everything else anew from it.
#[derive(Debug, Clone, Default)]
pub struct AdapterProbe {
    pub gpu_name: String,
    pub gpu_vendor: GpuVendor,
    pub vram_bytes: u64,
    /// Why no card can run the game, where none can.
    pub gpu_warning: Option<String>,
    kernel_hags: Option<bool>,
}

impl AdapterProbe {
    /// Asks every card (`larp_gpu::adapter::preflight`); the devices are released again.
    pub fn detect() -> Self {
        match larp_gpu::adapter::preflight() {
            Ok(gpu) => Self {
                kernel_hags: gpu.hardware_scheduling(),
                gpu_name: gpu.name,
                gpu_vendor: GpuVendor::from_pci_id(gpu.vendor),
                vram_bytes: gpu.vram_bytes,
                gpu_warning: None,
            },
            Err(detail) => Self { gpu_warning: Some(gpu_warning(&detail)), ..Self::default() },
        }
    }

    /// What a check of `hw` found, for a probe a test made by hand.
    #[cfg(test)]
    pub fn of(hw: &HardwareProbe) -> Self {
        Self {
            gpu_name: hw.gpu_name.clone(),
            gpu_vendor: hw.gpu_vendor,
            vram_bytes: hw.vram_bytes,
            gpu_warning: hw.gpu_warning.clone(),
            kernel_hags: hw.hags,
        }
    }
}

/// Reads the runtime DLLs, the NVIDIA DRS heap, the monitor and the caches for the card `adapter`
/// found. Quick enough for every save and start; the cards themselves are not asked again.
pub fn inspect_system(adapter: &AdapterProbe, cfg: &LauncherConfig, settings_pipeline_dir: &str) -> HardwareProbe {
    let AdapterProbe { gpu_name, gpu_vendor, vram_bytes, gpu_warning, kernel_hags } = adapter.clone();
    let ram_bytes = detect_system_ram();
    let os_build = detect_windows_build();
    let (monitor_width, monitor_height, monitor_hz) = detect_primary_monitor_mode();
    let runtime_root = cfg.resolved_runtime_root();

    let (nvidia_shader_heap_mb, nvidia_heap_can_install) = if gpu_vendor == GpuVendor::Nvidia
        && larp::native_nvidia_profiles()
    {
        match larp::query_nvidia_shader_heap_mb() {
            Some((mb, can_install)) => (Some(mb), can_install),
            None => (None, false),
        }
    } else {
        (None, false)
    };

    let agility_sdk_version = {
        let core = runtime_root.join("D3D12").join("D3D12Core.dll");
        fs::read(core).ok().and_then(|b| parse_agility_version(&b))
    };

    let dlss_dir = cfg.resolved_dlss_dir();
    let streamline_dir = cfg.resolved_streamline_dir();
    let dlss_present = dll_present(dlss_dir.as_deref(), Some(&runtime_root), "nvngx_dlss.dll");
    let dlss_fg_present = dll_present(dlss_dir.as_deref(), Some(&runtime_root), "nvngx_dlssg.dll")
        || dll_present(streamline_dir.as_deref(), None, "nvngx_dlssg.dll");
    let dlss_rr_present = crate::ray_reconstruction::library_present(cfg);
    let streamline_present = streamline_dir.is_some();
    let hags = hags_state(kernel_hags, registry_hags_mode());
    let fsr_dir = runtime_root.join("fsr");
    let fsr_present = dll_present(
        Some(&fsr_dir),
        Some(&runtime_root),
        "amd_fidelityfx_loader_dx12.dll",
    );

    let cache = inspect_cache(
        &cfg.resolved_cache_dir().join("shaders"),
        &cfg.resolved_pipelines_dir(settings_pipeline_dir),
    );

    HardwareProbe {
        gpu_name,
        gpu_warning,
        gpu_vendor,
        vram_bytes,
        ram_bytes,
        os_build,
        monitor_width,
        monitor_height,
        monitor_hz,
        nvidia_shader_heap_mb,
        nvidia_heap_can_install,
        agility_sdk_version,
        dlss_present,
        dlss_fg_present,
        dlss_rr_present,
        streamline_present,
        hags,
        fsr_present,
        cache,
    }
}

/// Inspects shader and pipeline cache folders cleanly without modifying them.
pub fn inspect_cache(shaders_dir: &Path, pipelines_dir: &Path) -> CacheStats {
    let (shaders_bytes, shaders_files) = dir_usage(shaders_dir);
    let stamp_path = shaders_dir.join(".legend-prewarm.stamp");
    let expected_line = format!("commit={}", larp::COMMIT_BUILT);
    let has_prewarm_stamp = fs::read_to_string(&stamp_path)
        .ok()
        .is_some_and(|text| text.lines().any(|l| l.trim() == expected_line));
    let (pipelines_bytes, pipelines_files) = dir_usage(pipelines_dir);
    let created_bin = pipelines_dir.join("created-pipelines.bin");
    let has_created_pipelines_bin = fs::metadata(&created_bin)
        .map(|m| m.is_file() && m.len() > 0)
        .unwrap_or(false);

    CacheStats {
        shaders_dir: shaders_dir.to_path_buf(),
        shaders_bytes,
        shaders_files,
        has_prewarm_stamp,
        pipelines_dir: pipelines_dir.to_path_buf(),
        pipelines_bytes,
        pipelines_files,
        has_created_pipelines_bin,
    }
}

/// Clears only the contents of a verified cache directory (`shaders` or `pipelines`),
/// refusing to touch root directories, game directories, or user save directories.
pub fn clear_cache_dir_safely(dir: &Path, expected_leaf: &str, game_exe: Option<&Path>) -> Result<u64> {
    if !dir.exists() {
        return Ok(0);
    }
    if !dir.is_dir() {
        bail!("{} is not a directory", dir.display());
    }
    if dir.parent().is_none() {
        bail!("refusing to clear filesystem root {}", dir.display());
    }
    if let Some(game_dir) = game_exe.and_then(Path::parent)
        && paths_overlap(dir, game_dir)
    {
        bail!("refusing to clear a path inside the read-only game directory");
    }
    let lower = dir.to_string_lossy().to_ascii_lowercase();
    if lower.contains("\\saves") || lower.contains("/saves") || lower.contains("\\storage") || lower.contains("/storage") {
        bail!("refusing to clear a save/storage directory: {}", dir.display());
    }
    // For custom pipeline cache dirs, allow non-"pipelines" leaf only if it doesn't look like a root or user profile.
    if expected_leaf == "shaders"
        && !dir
            .file_name()
            .is_some_and(|n| n.eq_ignore_ascii_case("shaders"))
    {
        bail!("refusing to clear unexpected shader cache path: {}", dir.display());
    }

    let mut removed_files = 0u64;
    for entry in fs::read_dir(dir).with_context(|| format!("reading {}", dir.display()))? {
        let entry = entry?;
        let path = entry.path();
        if path.is_dir() {
            let (_, count) = dir_usage(&path);
            fs::remove_dir_all(&path).with_context(|| format!("removing {}", path.display()))?;
            removed_files = removed_files.saturating_add(count);
        } else {
            fs::remove_file(&path).with_context(|| format!("removing {}", path.display()))?;
            removed_files = removed_files.saturating_add(1);
        }
    }
    Ok(removed_files)
}

/// Invokes `Legend.exe zip-logs` to package redacted diagnostic logs.
pub fn run_zip_logs(cfg: &LauncherConfig) -> Result<String> {
    let runtime_exe = cfg
        .resolved_runtime_exe()
        .context("could not locate running Legend executable")?;
    let mut cmd = Command::new(&runtime_exe);
    cmd.arg("zip-logs");
    if !cfg.data_dir.trim().is_empty() {
        cmd.env("LARP_DATA_DIR", cfg.data_dir.trim());
    }
    if !cfg.cache_dir.trim().is_empty() {
        cmd.env("LARP_CACHE_DIR", cfg.cache_dir.trim());
    }
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }
    let out = cmd
        .output()
        .with_context(|| format!("running {} zip-logs", runtime_exe.display()))?;
    let stdout = String::from_utf8_lossy(&out.stdout).trim().to_owned();
    let stderr = String::from_utf8_lossy(&out.stderr).trim().to_owned();
    if !out.status.success() {
        bail!(
            "Legend zip-logs failed (exit {:?}): {}",
            out.status.code(),
            if stderr.is_empty() { stdout } else { stderr }
        );
    }
    let summary = stdout
        .lines()
        .rev()
        .find(|l| l.contains("Logs zipped") || l.contains("No log files"))
        .unwrap_or(&stdout);
    Ok(summary.to_owned())
}

/// Sets the NVIDIA DRS shader heap for the running executable to 2048 MiB (`nv-profile --mb 2048 --current-only`),
/// trying directly first (succeeds silently if already elevated) and otherwise triggering a single
/// clean Windows UAC elevation prompt (`ShellExecuteExW` with `"runas"`).
///
/// Returns `Ok(true)` if the 2048 MiB profile was installed, `Ok(false)` if the user cancelled UAC.
#[cfg(windows)]
pub fn apply_nvidia_shader_heap_2048_elevated(exe: &Path) -> Result<bool> {
    use std::os::windows::process::CommandExt;
    use windows_sys::Win32::Foundation::{CloseHandle, ERROR_CANCELLED, GetLastError, WAIT_OBJECT_0};
    use windows_sys::Win32::System::Threading::{
        GetExitCodeProcess, INFINITE, WaitForSingleObject,
    };
    use windows_sys::Win32::UI::Shell::{
        SEE_MASK_NOCLOSEPROCESS, SHELLEXECUTEINFOW, ShellExecuteExW,
    };
    use windows_sys::Win32::UI::WindowsAndMessaging::SW_HIDE;

    const CREATE_NO_WINDOW: u32 = 0x0800_0000;

    // 1. Fast silent attempt (works immediately if already running elevated).
    if let Ok(status) = Command::new(exe)
        .args(["nv-profile", "--mb", "2048", "--current-only"])
        .creation_flags(CREATE_NO_WINDOW)
        .status()
        && status.success()
    {
        return Ok(true);
    }

    // 2. Single clean Windows UAC prompt for `Legend-FAC.exe nv-profile --mb 2048 --current-only`.
    let wide = |s: &str| s.encode_utf16().chain([0]).collect::<Vec<u16>>();
    let verb = wide("runas");
    let file = wide(&exe.to_string_lossy());
    let params = wide("nv-profile --mb 2048 --current-only");

    let mut info: SHELLEXECUTEINFOW = unsafe { std::mem::zeroed() };
    info.cbSize = std::mem::size_of::<SHELLEXECUTEINFOW>() as u32;
    info.fMask = SEE_MASK_NOCLOSEPROCESS;
    info.lpVerb = verb.as_ptr();
    info.lpFile = file.as_ptr();
    info.lpParameters = params.as_ptr();
    info.nShow = SW_HIDE;

    // SAFETY: All UTF-16 buffers live for the duration of `ShellExecuteExW`.
    let ok = unsafe { ShellExecuteExW(&mut info) };
    if ok == 0 {
        let err = unsafe { GetLastError() };
        if err == ERROR_CANCELLED {
            return Ok(false);
        }
        bail!("Windows elevation for NVIDIA shader heap failed (Win32 error {err})");
    }

    if !info.hProcess.is_null() {
        // SAFETY: Valid process handle returned by `ShellExecuteExW` with `SEE_MASK_NOCLOSEPROCESS`.
        unsafe {
            let waited = WaitForSingleObject(info.hProcess, INFINITE);
            let mut exit_code = 1u32;
            let got = GetExitCodeProcess(info.hProcess, &mut exit_code);
            let _ = CloseHandle(info.hProcess);
            if waited != WAIT_OBJECT_0 {
                bail!("Could not wait for NVIDIA profile repair");
            }
            if got != 0 && exit_code == 0 {
                return Ok(true);
            }
            bail!("nv-profile --mb 2048 --current-only exited with code {exit_code}");
        }
    }

    bail!("Missing NVIDIA profile repair process handle")
}

#[cfg(not(windows))]
pub fn apply_nvidia_shader_heap_2048_elevated(_exe: &Path) -> Result<bool> {
    Ok(false)
}

/// Opens a folder or URL in Windows Explorer / default browser.
pub fn open_with_shell(target: &str) {
    #[cfg(windows)]
    {
        use windows_sys::Win32::UI::Shell::ShellExecuteW;
        use windows_sys::Win32::UI::WindowsAndMessaging::SW_SHOWNORMAL;

        let wide = |s: &str| s.encode_utf16().chain([0]).collect::<Vec<u16>>();
        let verb = wide("open");
        let file = wide(target);
        // SAFETY: null-terminated UTF-16 pointers live across the Win32 call.
        unsafe {
            ShellExecuteW(
                std::ptr::null_mut(),
                verb.as_ptr(),
                file.as_ptr(),
                std::ptr::null(),
                std::ptr::null(),
                SW_SHOWNORMAL,
            );
        }
    }
    #[cfg(not(windows))]
    {
        let _ = target;
    }
}

/// Formats byte sizes cleanly (`142.3 MB`, `1.84 GB`, `0 B`).
pub fn format_bytes(bytes: u64) -> String {
    const KIB: f64 = 1024.0;
    const MIB: f64 = KIB * 1024.0;
    const GIB: f64 = MIB * 1024.0;
    let b = bytes as f64;
    if b >= GIB {
        format!("{:.2} GiB", b / GIB)
    } else if b >= MIB {
        format!("{:.1} MiB", b / MIB)
    } else if b >= KIB {
        format!("{:.1} KiB", b / KIB)
    } else {
        format!("{bytes} B")
    }
}

/// Whether `a` and `b` are the same folder or one lies inside the other
/// (case-insensitive, after resolving what can be resolved).
pub(crate) fn paths_overlap(a: &Path, b: &Path) -> bool {
    let norm = |p: &Path| {
        p.canonicalize()
            .unwrap_or_else(|_| p.to_path_buf())
            .to_string_lossy()
            .to_ascii_lowercase()
    };
    let na = norm(a);
    let nb = norm(b);
    na == nb || na.starts_with(&format!("{nb}\\")) || nb.starts_with(&format!("{na}\\"))
}

fn dll_present(primary_dir: Option<&Path>, fallback_dir: Option<&Path>, name: &str) -> bool {
    primary_dir.is_some_and(|d| d.join(name).is_file())
        || fallback_dir.is_some_and(|d| d.join(name).is_file())
}

fn dir_usage(dir: &Path) -> (u64, u64) {
    if !dir.is_dir() {
        return (0, 0);
    }
    let mut stack = vec![dir.to_path_buf()];
    let mut total_bytes = 0u64;
    let mut total_files = 0u64;
    while let Some(cur) = stack.pop() {
        let Ok(rd) = fs::read_dir(&cur) else {
            continue;
        };
        for entry in rd.flatten() {
            let Ok(ft) = entry.file_type() else {
                continue;
            };
            if ft.is_dir() {
                stack.push(entry.path());
            } else if ft.is_file() {
                total_files = total_files.saturating_add(1);
                if let Ok(meta) = entry.metadata() {
                    total_bytes = total_bytes.saturating_add(meta.len());
                }
            }
        }
    }
    (total_bytes, total_files)
}

/// Reads the Agility SDK minor version (`1.<sdk>.<patch>.0`) from `VS_FIXEDFILEINFO`.
pub fn parse_agility_version(dll: &[u8]) -> Option<u32> {
    let sig = 0xFEEF_04BD_u32.to_le_bytes();
    let at = dll.windows(4).position(|w| w == sig)?;
    let most = u32::from_le_bytes(dll.get(at + 8..at + 12)?.try_into().ok()?);
    let (major, minor) = (most >> 16, most & 0xFFFF);
    (major == 1 && minor >= 600).then_some(minor)
}

#[cfg(windows)]
fn detect_system_ram() -> u64 {
    use windows_sys::Win32::System::SystemInformation::{GlobalMemoryStatusEx, MEMORYSTATUSEX};

    let mut status: MEMORYSTATUSEX = unsafe { std::mem::zeroed() };
    status.dwLength = std::mem::size_of::<MEMORYSTATUSEX>() as u32;
    // SAFETY: `status` is properly initialized with `dwLength`.
    let ok = unsafe { GlobalMemoryStatusEx(&mut status) };
    if ok != 0 {
        status.ullTotalPhys
    } else {
        0
    }
}

#[cfg(not(windows))]
fn detect_system_ram() -> u64 {
    0
}

#[cfg(windows)]
fn detect_windows_build() -> u32 {
    use windows_sys::Win32::System::LibraryLoader::{GetModuleHandleW, GetProcAddress};

    #[repr(C)]
    struct RtlOsVersionInfoW {
        size: u32,
        major: u32,
        minor: u32,
        build: u32,
        platform: u32,
        csd: [u16; 128],
    }

    type RtlGetVersionFn = unsafe extern "system" fn(*mut RtlOsVersionInfoW) -> i32;

    let ntdll: Vec<u16> = "ntdll.dll\0".encode_utf16().collect();
    // SAFETY: Standard ntdll lookup and RtlGetVersion call with initialized struct size.
    unsafe {
        let hmod = GetModuleHandleW(ntdll.as_ptr());
        if hmod.is_null() {
            return 0;
        }
        let Some(proc) = GetProcAddress(hmod, c"RtlGetVersion".as_ptr().cast()) else {
            return 0;
        };
        let func: RtlGetVersionFn = std::mem::transmute(proc);
        let mut info: RtlOsVersionInfoW = std::mem::zeroed();
        info.size = std::mem::size_of::<RtlOsVersionInfoW>() as u32;
        if func(&mut info) == 0 {
            info.build
        } else {
            0
        }
    }
}

#[cfg(not(windows))]
fn detect_windows_build() -> u32 {
    0
}

/// HAGS as the graphics kernel reports it for the selected card. Only where it gave no
/// answer does the registry's `HwSchMode` count (2 on, 1 off); a missing value there is
/// Windows' default and says nothing.
fn hags_state(kernel: Option<bool>, registry: Option<u32>) -> Option<bool> {
    kernel.or(match registry {
        Some(2) => Some(true),
        Some(1) => Some(false),
        _ => None,
    })
}

#[cfg(windows)]
fn registry_hags_mode() -> Option<u32> {
    use windows_sys::Win32::System::Registry::{HKEY_LOCAL_MACHINE, RRF_RT_REG_DWORD, RegGetValueW};

    let wide = |s: &str| s.encode_utf16().chain([0]).collect::<Vec<u16>>();
    let key = wide(r"SYSTEM\CurrentControlSet\Control\GraphicsDrivers");
    let value = wide("HwSchMode");
    let mut mode: u32 = 0;
    let mut size = std::mem::size_of::<u32>() as u32;
    // SAFETY: NUL-terminated UTF-16 key/value names and a 4-byte DWORD output buffer.
    let status = unsafe {
        RegGetValueW(
            HKEY_LOCAL_MACHINE,
            key.as_ptr(),
            value.as_ptr(),
            RRF_RT_REG_DWORD,
            std::ptr::null_mut(),
            (&raw mut mode).cast(),
            &mut size,
        )
    };
    (status == 0).then_some(mode)
}

#[cfg(not(windows))]
fn registry_hags_mode() -> Option<u32> {
    None
}

#[cfg(windows)]
fn detect_primary_monitor_mode() -> (u32, u32, u32) {
    use windows_sys::Win32::Graphics::Gdi::{
        DEVMODEW, ENUM_CURRENT_SETTINGS, EnumDisplaySettingsW,
    };
    // SAFETY: Standard Win32 display mode query with initialized `dmSize`.
    unsafe {
        let mut dm: DEVMODEW = std::mem::zeroed();
        dm.dmSize = std::mem::size_of::<DEVMODEW>() as u16;
        if EnumDisplaySettingsW(std::ptr::null(), ENUM_CURRENT_SETTINGS, &mut dm) != 0
            && dm.dmPelsWidth > 0
            && dm.dmPelsHeight > 0
        {
            let hz = if dm.dmDisplayFrequency > 1 {
                dm.dmDisplayFrequency
            } else {
                60
            };
            return (dm.dmPelsWidth, dm.dmPelsHeight, hz);
        }
    }
    (1920, 1080, 60)
}

#[cfg(not(windows))]
fn detect_primary_monitor_mode() -> (u32, u32, u32) {
    (1920, 1080, 60)
}

pub(crate) const GPU_HELP: &str = "Update your graphics driver. On a hybrid PC, choose the dedicated GPU for \
    Legend-FAC.exe in Windows Settings > System > Display > Graphics. If the hardware lacks a required feature, \
    use a compatible GPU.";

fn gpu_warning(detail: &str) -> String {
    format!("No GPU passed the D3D12 check.\n{}\n{GPU_HELP}", detail.replace(" | ", "\n"))
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A card that Windows 11 schedules by default has no registry value; a value that waits
    /// for a reboot must not win over what runs now; no answer at all stays unknown.
    #[test]
    fn hags_follows_the_kernel_and_never_guesses_from_a_missing_registry_value() {
        assert_eq!(hags_state(Some(true), None), Some(true));
        assert_eq!(hags_state(Some(false), Some(2)), Some(false));
        assert_eq!(hags_state(Some(true), Some(1)), Some(true));
        assert_eq!(hags_state(None, Some(2)), Some(true));
        assert_eq!(hags_state(None, Some(1)), Some(false));
        assert_eq!(hags_state(None, None), None);
        assert_eq!(hags_state(None, Some(0)), None);
    }

    #[test]
    fn heap_guard_rechecks_after_a_driver_reset_and_cancellation() {
        let mut hw = HardwareProbe {
            gpu_vendor: GpuVendor::Nvidia,
            nvidia_shader_heap_mb: Some(Some(2048)),
            nvidia_heap_can_install: true,
            ..Default::default()
        };
        assert_eq!(hw.heap_action(false), HeapAction::Ready);
        for small in [None, Some(512), Some(768)] {
            hw.nvidia_shader_heap_mb = Some(small);
            assert_eq!(hw.heap_action(false), HeapAction::Offer);
            assert_eq!(hw.heap_action(true), HeapAction::Offer);
            assert!(!hw.verified_heap_repair());
        }
        hw.nvidia_heap_can_install = false;
        assert_eq!(hw.heap_action(true), HeapAction::Block);
        hw.nvidia_shader_heap_mb = None;
        assert_eq!(hw.heap_action(true), HeapAction::Block);
        assert_eq!(hw.heap_action(false), HeapAction::Ready);
        assert!(!hw.verified_heap_repair());
        hw.nvidia_shader_heap_mb = Some(Some(2048));
        assert!(!hw.verified_heap_repair());
        hw.nvidia_heap_can_install = true;
        assert!(hw.verified_heap_repair());
        assert_eq!(hw.heap_action(true), HeapAction::Ready);
        hw.gpu_warning = Some("adapter changed".into());
        assert!(!hw.verified_heap_repair());
    }

    #[test]
    fn heap_guard_respects_other_vendors_and_existing_supported_sizes() {
        let mut hw = HardwareProbe {
            nvidia_shader_heap_mb: Some(None),
            nvidia_heap_can_install: true,
            ..Default::default()
        };
        for vendor in [GpuVendor::Intel, GpuVendor::Amd, GpuVendor::Unknown] {
            hw.gpu_vendor = vendor;
            assert_eq!(hw.heap_action(false), HeapAction::Ready);
            assert!(!hw.verified_heap_repair());
        }
        hw.gpu_vendor = GpuVendor::Nvidia;
        for mb in [1024, 2048, 3072] {
            hw.nvidia_shader_heap_mb = Some(Some(mb));
            assert_eq!(hw.heap_action(false), HeapAction::Ready);
            assert_eq!(hw.verified_heap_repair(), mb >= 2048);
        }
    }

    #[test]
    fn gpu_banner_preserves_each_failure_and_explains_hybrid_selection() {
        let warning = gpu_warning("Intel iGPU — SV_Barycentrics=false | AMD discrete — DXR 1.0");
        assert!(warning.contains("Intel iGPU — SV_Barycentrics=false\nAMD discrete — DXR 1.0"));
        assert!(warning.contains("driver") && warning.contains("dedicated GPU") && warning.contains("hardware"));
    }

    #[test]
    fn formats_byte_sizes_cleanly() {
        assert_eq!(format_bytes(0), "0 B");
        assert_eq!(format_bytes(512), "512 B");
        assert_eq!(format_bytes(2048), "2.0 KiB");
        assert_eq!(format_bytes(5 * 1024 * 1024), "5.0 MiB");
        assert_eq!(format_bytes(2 * 1024 * 1024 * 1024), "2.00 GiB");
    }

    #[test]
    fn nvidia_arch_matches_the_runtime_mfg_classifier_cases() {
        use NvidiaArch::*;
        // Same cases as `larp_gpu::mfg::tests::gpu_architecture_classification`.
        for (name, arch) in [
            ("NVIDIA GeForce RTX 5090", Blackwell),
            ("nvidia geforce rtx 5070 ti", Blackwell),
            ("NVIDIA RTX PRO 6000 Blackwell", Blackwell),
            ("NVIDIA GeForce RTX 4090", Ada),
            ("NVIDIA GeForce RTX 4060 Laptop GPU", Ada),
            ("NVIDIA RTX 5000 Ada Generation", Ada),
            ("NVIDIA RTX 6000 Ada", Ada),
            ("NVIDIA RTX 2000 Ada Generation", Ada),
            ("NVIDIA L40S", Ada),
            ("NVIDIA L40", Ada),
            ("NVIDIA GeForce RTX 3080", AmpereTuring),
            ("NVIDIA GeForce RTX 2080 Ti", AmpereTuring),
            ("NVIDIA RTX A5000", AmpereTuring),
            ("Quadro RTX 4000", AmpereTuring),
            ("Quadro RTX 6000", AmpereTuring),
            ("NVIDIA TITAN RTX", AmpereTuring),
            ("AMD Radeon RX 7900 XTX", Other),
            ("Microsoft Basic Display Adapter", Other),
        ] {
            assert_eq!(classify_nvidia_arch(name), arch, "{name}");
        }
        // Launcher-relevant extras: the 3060 Ti test PC and RTX 50 laptops are not mixed up.
        assert_eq!(classify_nvidia_arch("NVIDIA GeForce RTX 3060 Ti"), AmpereTuring);
        assert_eq!(classify_nvidia_arch("NVIDIA GeForce RTX 3050"), AmpereTuring);
        assert_eq!(classify_nvidia_arch("NVIDIA GeForce RTX 5060 Laptop GPU"), Blackwell);

        let hw = |name: &str, vendor| HardwareProbe { gpu_name: name.to_owned(), gpu_vendor: vendor, ..HardwareProbe::default() };
        assert!(hw("NVIDIA GeForce RTX 5080", GpuVendor::Nvidia).is_nvidia_blackwell());
        assert!(!hw("NVIDIA GeForce RTX 4080", GpuVendor::Nvidia).is_nvidia_blackwell());
        assert!(!hw("NVIDIA GeForce RTX 5080", GpuVendor::Unknown).is_nvidia_blackwell());
    }

    #[test]
    fn parses_agility_sdk_version_from_fixed_file_info() {
        let mut bytes = vec![0u8; 16];
        bytes.extend_from_slice(&0xFEEF_04BD_u32.to_le_bytes());
        bytes.extend_from_slice(&0x0001_0000_u32.to_le_bytes());
        bytes.extend_from_slice(&((1u32 << 16) | 620u32).to_le_bytes());
        assert_eq!(parse_agility_version(&bytes), Some(620));
    }

    #[test]
    fn cache_inspector_and_safe_clear_protect_saves_and_game_dir() {
        let base = std::env::temp_dir().join(format!("legend-cache-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        let shaders = base.join("shaders");
        let pipelines = base.join("pipelines");
        let saves = base.join("saves");
        fs::create_dir_all(&shaders).unwrap();
        fs::create_dir_all(&pipelines).unwrap();
        fs::create_dir_all(&saves).unwrap();

        fs::write(shaders.join("abc.dxil"), vec![1u8; 4096]).unwrap();
        fs::write(pipelines.join("created-pipelines.bin"), vec![2u8; 128]).unwrap();
        fs::write(saves.join("slot0.sav"), b"precious").unwrap();

        let stats = inspect_cache(&shaders, &pipelines);
        assert!(stats.is_warm());
        assert_eq!(stats.shaders_files, 1);
        assert_eq!(stats.shaders_bytes, 4096);
        assert!(stats.has_created_pipelines_bin);

        // Must refuse clearing saves directory.
        assert!(clear_cache_dir_safely(&saves, "pipelines", None).is_err());
        assert!(saves.join("slot0.sav").is_file());

        // Must clear shader cache safely.
        let removed = clear_cache_dir_safely(&shaders, "shaders", None).unwrap();
        assert_eq!(removed, 1);
        let stats_after = inspect_cache(&shaders, &pipelines);
        assert!(!stats_after.is_warm());
        assert_eq!(stats_after.shaders_files, 0);

        let _ = fs::remove_dir_all(&base);
    }
}
