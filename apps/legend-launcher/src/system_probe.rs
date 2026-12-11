//! Hardware, runtime DLL, Agility SDK, and shader/pipeline cache inspection.
//!
//! Uses DXGI adapter enumeration only (ZERO D3D12 device creation!) and
//! `GlobalMemoryStatusEx` for system RAM.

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

#[derive(Debug, Clone, Default)]
pub struct HardwareProbe {
    pub gpu_name: String,
    pub gpu_vendor: GpuVendor,
    pub vram_bytes: u64,
    pub ram_bytes: u64,
    pub os_build: u32,
    pub agility_sdk_version: Option<u32>,
    pub dlss_present: bool,
    pub dlss_fg_present: bool,
    pub fsr_present: bool,
    pub cache: CacheStats,
}

impl HardwareProbe {
    pub fn vram_gib(&self) -> f64 {
        self.vram_bytes as f64 / (1024.0 * 1024.0 * 1024.0)
    }

    pub fn ram_gib(&self) -> f64 {
        self.ram_bytes as f64 / (1024.0 * 1024.0 * 1024.0)
    }

    /// Windows 10 (build < 22000) inbox D3D12 lacks Enhanced Barriers (`D3D12_OPTIONS12`),
    /// so `D3D12\D3D12Core.dll` (Agility SDK 1.620+) is strictly required beside `LegendRun.exe`.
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

/// Runs a complete hardware, runtime DLL, and cache inspection.
pub fn inspect_system(cfg: &LauncherConfig, settings_pipeline_dir: &str) -> HardwareProbe {
    let (gpu_name, gpu_vendor, vram_bytes) = detect_primary_gpu();
    let ram_bytes = detect_system_ram();
    let os_build = detect_windows_build();
    let runtime_root = cfg.resolved_runtime_root();

    let agility_sdk_version = {
        let core = runtime_root.join("D3D12").join("D3D12Core.dll");
        fs::read(core).ok().and_then(|b| parse_agility_version(&b))
    };

    let dlss_dir = cfg.resolved_dlss_dir();
    let dlss_present = dll_present(dlss_dir.as_deref(), Some(&runtime_root), "nvngx_dlss.dll");
    let dlss_fg_present = dll_present(dlss_dir.as_deref(), Some(&runtime_root), "nvngx_dlssg.dll");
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
        gpu_vendor,
        vram_bytes,
        ram_bytes,
        os_build,
        agility_sdk_version,
        dlss_present,
        dlss_fg_present,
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

fn paths_overlap(a: &Path, b: &Path) -> bool {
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

#[cfg(windows)]
fn detect_primary_gpu() -> (String, GpuVendor, u64) {
    use windows::Win32::Graphics::Dxgi::{CreateDXGIFactory1, DXGI_ADAPTER_FLAG_SOFTWARE, IDXGIFactory1};

    // SAFETY: Pure DXGI enumeration — creates NO D3D12 device.
    let Ok(factory) = (unsafe { CreateDXGIFactory1::<IDXGIFactory1>() }) else {
        return (String::new(), GpuVendor::Unknown, 0);
    };

    let mut best: Option<(String, GpuVendor, u64)> = None;
    for index in 0..16u32 {
        // SAFETY: Valid factory instance and sequential adapter index.
        let Ok(adapter) = (unsafe { factory.EnumAdapters1(index) }) else {
            break;
        };
        // SAFETY: Valid IDXGIAdapter1 instance.
        let Ok(desc) = (unsafe { adapter.GetDesc1() }) else {
            continue;
        };
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE.0 as u32) != 0 {
            continue;
        }
        let nul = desc
            .Description
            .iter()
            .position(|&c| c == 0)
            .unwrap_or(desc.Description.len());
        let name = String::from_utf16_lossy(&desc.Description[..nul]).trim().to_owned();
        let vendor = GpuVendor::from_pci_id(desc.VendorId);
        let vram = desc.DedicatedVideoMemory as u64;
        if best.as_ref().is_none_or(|b| vram > b.2) {
            best = Some((name, vendor, vram));
        }
    }
    best.unwrap_or_else(|| (String::new(), GpuVendor::Unknown, 0))
}

#[cfg(not(windows))]
fn detect_primary_gpu() -> (String, GpuVendor, u64) {
    (String::new(), GpuVendor::Unknown, 0)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn formats_byte_sizes_cleanly() {
        assert_eq!(format_bytes(0), "0 B");
        assert_eq!(format_bytes(512), "512 B");
        assert_eq!(format_bytes(2048), "2.0 KiB");
        assert_eq!(format_bytes(5 * 1024 * 1024), "5.0 MiB");
        assert_eq!(format_bytes(2 * 1024 * 1024 * 1024), "2.00 GiB");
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
