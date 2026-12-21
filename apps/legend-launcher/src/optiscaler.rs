// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! OptiScaler support for the launcher: detection beside `Legend-FAC.exe`, safe
//! on/off parking, conflict checks, the DLSS 5 Neural Rendering switch and
//! GPU-matched download links.
//!
//! Legend never ships OptiScaler or any third-party DLL. The launcher only
//! finds what the player placed next to `Legend-FAC.exe`, renames the proxy DLL
//! to park it, and writes exactly one key (`[DlssNr] Enabled`) of
//! `OptiScaler.ini` after a byte-verified backup. The read-only game folder is
//! never written.

use std::fs;
use std::path::{Path, PathBuf};

use anyhow::{Context, Result, bail};

use crate::system_probe::{GpuVendor, HardwareProbe, NvidiaArch, paths_overlap};

/// File names OptiScaler can be installed as (its README / installer list).
pub const PROXY_NAMES: &[&str] = &[
    "dxgi.dll",
    "winmm.dll",
    "version.dll",
    "dbghelp.dll",
    "d3d12.dll",
    "wininet.dll",
    "winhttp.dll",
];
/// The name under which an active OptiScaler was seen to end Legend at its start with a stack
/// overflow (20.12.2026; what calls what there is not known). That does not make the others safe
/// on every PC.
const RISKY_PROXY: &str = "version.dll";
/// Suffix of a proxy DLL the launcher parked ("OptiScaler off").
pub const PARKED_SUFFIX: &str = ".legend-off";
pub const INI_NAME: &str = "OptiScaler.ini";
/// Runtime the OptiScaler NR fork needs beside OptiScaler or the game executable.
pub const NR_RUNTIME: &str = "nvngx_dlssnr.dll";
/// Minimum NVIDIA driver for DLSS Neural Rendering (hundredths: 610.88).
pub const NR_MIN_DRIVER: u32 = 61_088;
/// Recommended NVIDIA driver for DLSS Neural Rendering (hundredths: 616.64).
pub const NR_RECOMMENDED_DRIVER: u32 = 61_664;

const SIGNATURE: &[u8] = b"OptiScaler";
const BACKUP_DIR: &str = "_legend-backups";
const PARK_DIR: &str = "_legend-parked";

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum OptiState {
    #[default]
    Absent,
    Active,
    Parked,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum OptiVariant {
    #[default]
    Official,
    /// The Neural Rendering fork (shipped by dlss-unlocked): its ini has `[DlssNr]`.
    NeuralRendering,
}

/// Everything the launcher knows about OptiScaler next to `Legend-FAC.exe`.
#[derive(Debug, Clone, Default)]
pub struct OptiScan {
    pub state: OptiState,
    pub variant: OptiVariant,
    /// Proxy DLL name (`dxgi.dll`, ...) of an active or parked install (the first in
    /// [`PROXY_NAMES`]' order if there are several).
    pub proxy: Option<String>,
    /// Every active proxy DLL. More than one is a conflict: Windows loads them all.
    pub active_proxies: Vec<String>,
    pub ini: Option<PathBuf>,
    /// OptiScaler's own frame generation is switched on in `OptiScaler.ini`.
    pub optifg_on: bool,
    /// `[DlssNr]` exists in `OptiScaler.ini`.
    pub nr_supported: bool,
    /// `[DlssNr] Enabled=true`.
    pub nr_enabled: bool,
    pub nr_runtime_present: bool,
    /// A Neural Rendering runtime under a wrong name or in a wrong folder.
    pub nr_runtime_misplaced: Option<PathBuf>,
    /// NVIDIA driver version in hundredths (`59649` = 596.49), when known.
    pub nvidia_driver: Option<u32>,
    /// A `D3D12Core.dll` directly beside `Legend-FAC.exe` (Legend's lives in `D3D12\`).
    pub foreign_d3d12core: Option<PathBuf>,
    /// Folders holding OptiScaler files where they do not load.
    pub misplaced: Vec<PathBuf>,
}

impl OptiScan {
    pub fn present(&self) -> bool {
        self.state != OptiState::Absent
    }

    /// The installed NVIDIA driver runs Neural Rendering but is older than recommended.
    pub fn nr_driver_below_recommended(&self) -> Option<u32> {
        self.nvidia_driver
            .filter(|&d| (NR_MIN_DRIVER..NR_RECOMMENDED_DRIVER).contains(&d))
    }

    pub fn conflict_count(&self) -> usize {
        usize::from(self.foreign_d3d12core.is_some())
            + usize::from(!self.misplaced.is_empty())
            + usize::from(self.nr_runtime_misplaced.is_some())
            + usize::from(self.several_active())
            + usize::from(self.risky_proxy_active())
    }

    /// Whether OptiScaler is active as `version.dll` ([`RISKY_PROXY`]).
    pub fn risky_proxy_active(&self) -> bool {
        self.active_proxies.iter().any(|p| p == RISKY_PROXY)
    }

    pub fn several_active(&self) -> bool {
        self.active_proxies.len() > 1
    }

    /// Why the Neural Rendering switch cannot be turned on, if it cannot. The card comes first:
    /// without an RTX card another OptiScaler build would not help.
    pub fn nr_block(&self, hw: &HardwareProbe) -> Option<NrBlock> {
        if !is_rtx(hw) {
            return Some(NrBlock::NotNvidia);
        }
        if self.ini.is_none() || !self.nr_supported {
            return Some(NrBlock::NeedsFork);
        }
        if let Some(driver) = self.nvidia_driver
            && driver < NR_MIN_DRIVER
        {
            return Some(NrBlock::DriverTooOld(driver));
        }
        if !self.nr_runtime_present {
            return Some(NrBlock::NoRuntime);
        }
        None
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NrBlock {
    NeedsFork,
    /// Not an NVIDIA RTX card.
    NotNvidia,
    DriverTooOld(u32),
    NoRuntime,
}

fn is_rtx(hw: &HardwareProbe) -> bool {
    hw.nvidia_arch() != NvidiaArch::Other
}

/// `59649` -> `"596.49"`.
pub fn driver_label(hundredths: u32) -> String {
    format!("{}.{:02}", hundredths / 100, hundredths % 100)
}

/// Scans `root` (the folder of `Legend-FAC.exe`) and, read-only, the game folder.
pub fn scan(root: &Path, game_dir: Option<&Path>, nvidia_driver: Option<u32>) -> OptiScan {
    let mut out = OptiScan {
        nvidia_driver,
        ..OptiScan::default()
    };

    let named = |suffix: &str| {
        let suffix = suffix.to_owned();
        PROXY_NAMES
            .iter()
            .filter(move |name| has_signature(&root.join(format!("{name}{suffix}"))))
            .map(|name| (*name).to_owned())
    };
    out.active_proxies = named("").collect();
    if let Some(active) = out.active_proxies.first() {
        out.state = OptiState::Active;
        out.proxy = Some(active.clone());
    } else if let Some(parked) = named(PARKED_SUFFIX).next() {
        out.state = OptiState::Parked;
        out.proxy = Some(parked);
    }

    let ini = root.join(INI_NAME);
    if ini.is_file() {
        if let Ok(text) = fs::read_to_string(&ini) {
            let flags = read_ini_flags(&text);
            out.optifg_on = flags.optifg_on;
            out.nr_supported = flags.nr_section;
            out.nr_enabled = flags.nr_enabled;
            if flags.nr_section {
                out.variant = OptiVariant::NeuralRendering;
            }
        }
        out.ini = Some(ini);
    }

    out.nr_runtime_present = root.join(NR_RUNTIME).is_file();
    if !out.nr_runtime_present {
        let candidates = [
            root.join("nvngx.dll_dlssnr.dll"),
            root.join("dlss").join(NR_RUNTIME),
            root.join("dlss").join("nvngx.dll_dlssnr.dll"),
        ];
        out.nr_runtime_misplaced = candidates.into_iter().find(|p| p.is_file());
    }

    let core = root.join("D3D12Core.dll");
    if core.is_file() {
        out.foreign_d3d12core = Some(core);
    }

    let dlss = root.join("dlss");
    if folder_has_optiscaler(&dlss) {
        out.misplaced.push(dlss);
    }
    if let Some(game) = game_dir
        && !paths_overlap(game, root)
        && folder_has_optiscaler(game)
    {
        out.misplaced.push(game.to_path_buf());
    }
    out
}

fn folder_has_optiscaler(dir: &Path) -> bool {
    dir.join(INI_NAME).is_file() || PROXY_NAMES.iter().any(|n| has_signature(&dir.join(n)))
}

/// Whether `path` is a file that names OptiScaler in its bytes (tells an
/// OptiScaler `dxgi.dll` apart from ReShade, Special K or the system DLL).
fn has_signature(path: &Path) -> bool {
    let Ok(meta) = fs::metadata(path) else {
        return false;
    };
    if !meta.is_file() || meta.len() > 256 * 1024 * 1024 {
        return false;
    }
    fs::read(path).is_ok_and(|bytes| contains(&bytes, SIGNATURE))
}

fn contains(haystack: &[u8], needle: &[u8]) -> bool {
    let Some((&first, rest)) = needle.split_first() else {
        return true;
    };
    let mut at = 0usize;
    while let Some(pos) = haystack[at..].iter().position(|&b| b == first) {
        let start = at + pos;
        if haystack[start + 1..].starts_with(rest) {
            return true;
        }
        at = start + 1;
        if at >= haystack.len() {
            break;
        }
    }
    false
}

#[derive(Debug, Default, PartialEq, Eq)]
struct IniFlags {
    optifg_on: bool,
    nr_section: bool,
    nr_enabled: bool,
}

fn read_ini_flags(text: &str) -> IniFlags {
    let mut flags = IniFlags::default();
    let mut section = String::new();
    for raw in text.lines() {
        let line = raw.trim();
        if line.is_empty() || line.starts_with(';') || line.starts_with('#') {
            continue;
        }
        if let Some(name) = line.strip_prefix('[').and_then(|l| l.strip_suffix(']')) {
            section = name.trim().to_ascii_lowercase();
            if section == "dlssnr" {
                flags.nr_section = true;
            }
            continue;
        }
        let Some((key, value)) = line.split_once('=') else {
            continue;
        };
        let key = key.trim().to_ascii_lowercase();
        let value = value
            .split([';', '#'])
            .next()
            .unwrap_or_default()
            .trim()
            .to_ascii_lowercase();
        match (section.as_str(), key.as_str()) {
            ("framegen", "enabled") if value == "true" => flags.optifg_on = true,
            // Older OptiScaler builds: `FGType=optifg` / `nukems`.
            ("framegen", "fgtype") if !matches!(value.as_str(), "" | "auto" | "nofg" | "nofg0") => {
                flags.optifg_on = true;
            }
            ("dlssnr", "enabled") => flags.nr_enabled = value == "true",
            _ => {}
        }
    }
    flags
}

fn refuse_game_folder(root: &Path, game_dir: Option<&Path>) -> Result<()> {
    if let Some(game) = game_dir
        && paths_overlap(root, game)
    {
        bail!("refusing to change files inside the read-only game folder");
    }
    Ok(())
}

/// Turns OptiScaler on or off by renaming its proxy DLL (`dxgi.dll` <->
/// `dxgi.dll.legend-off`). `OptiScaler.ini` and everything else stay as they are.
pub fn set_enabled(root: &Path, proxy: &str, enable: bool, game_dir: Option<&Path>) -> Result<()> {
    refuse_game_folder(root, game_dir)?;
    if !PROXY_NAMES.contains(&proxy) {
        bail!("{proxy} is not an OptiScaler proxy name");
    }
    let live = root.join(proxy);
    let parked = root.join(format!("{proxy}{PARKED_SUFFIX}"));
    let (from, to) = if enable { (&parked, &live) } else { (&live, &parked) };
    if !from.is_file() {
        bail!("{} not found", from.display());
    }
    if to.exists() {
        bail!("{} already exists; remove it first", to.display());
    }
    fs::rename(from, to).with_context(|| {
        format!("renaming {} (close the game first if it is running)", from.display())
    })
}

/// Turns OptiScaler off whatever it is installed as: every active proxy DLL is parked. Turning
/// it on again ([`set_enabled`] with [`OptiScan::proxy`]) brings one back, which also ends a
/// conflict of several.
///
/// All or none: every proxy is checked before the first is renamed, and where a rename fails the
/// ones parked before are put back. The error names any that could not be.
pub fn turn_off(root: &Path, scan: &OptiScan, game_dir: Option<&Path>) -> Result<()> {
    turn_off_with(root, scan, game_dir, |from, to| fs::rename(from, to))
}

fn turn_off_with(
    root: &Path,
    scan: &OptiScan,
    game_dir: Option<&Path>,
    mut rename: impl FnMut(&Path, &Path) -> std::io::Result<()>,
) -> Result<()> {
    refuse_game_folder(root, game_dir)?;
    let mut moves = Vec::with_capacity(scan.active_proxies.len());
    for proxy in &scan.active_proxies {
        if !PROXY_NAMES.contains(&proxy.as_str()) {
            bail!("{proxy} is not an OptiScaler proxy name");
        }
        let live = root.join(proxy);
        let parked = root.join(format!("{proxy}{PARKED_SUFFIX}"));
        if !live.is_file() {
            bail!("{} not found", live.display());
        }
        // The scan may be older than the file: another mod's DLL of that name is not ours to park.
        if !has_signature(&live) {
            bail!("{} is no longer OptiScaler; rescan first", live.display());
        }
        if parked.exists() {
            bail!("{} already exists; remove it first", parked.display());
        }
        moves.push((live, parked));
    }
    for (done, (from, to)) in moves.iter().enumerate() {
        let Err(e) = rename(from, to) else {
            continue;
        };
        let still_parked: Vec<String> = moves[..done]
            .iter()
            .rev()
            .filter(|(live, parked)| rename(parked, live).is_err())
            .map(|(_, parked)| parked.display().to_string())
            .collect();
        let partly = if still_parked.is_empty() {
            "nothing was changed".to_owned()
        } else {
            format!("OptiScaler is now only partly off: could not put back {}", still_parked.join(", "))
        };
        return Err(e).with_context(|| {
            format!("renaming {} (close the game first if it is running); {partly}", from.display())
        });
    }
    Ok(())
}

/// Moves a foreign `D3D12Core.dll` from beside `Legend-FAC.exe` into
/// `_legend-parked\` so it cannot replace Legend's Agility SDK. Returns the new path.
pub fn park_foreign_d3d12core(root: &Path, game_dir: Option<&Path>) -> Result<PathBuf> {
    refuse_game_folder(root, game_dir)?;
    let core = root.join("D3D12Core.dll");
    if !core.is_file() {
        bail!("no D3D12Core.dll beside Legend-FAC.exe");
    }
    let dir = root.join(PARK_DIR);
    fs::create_dir_all(&dir).with_context(|| format!("creating {}", dir.display()))?;
    let mut target = dir.join("D3D12Core.dll");
    if target.exists() {
        target = dir.join(format!("D3D12Core.{}.dll", unix_secs()));
    }
    fs::rename(&core, &target).with_context(|| format!("moving {}", core.display()))?;
    Ok(target)
}

/// Sets `[DlssNr] Enabled` in `OptiScaler.ini` and changes nothing else. A
/// byte-verified copy of the old file goes to `_legend-backups\` first.
/// Returns the backup path.
pub fn set_nr_enabled(root: &Path, enable: bool, game_dir: Option<&Path>) -> Result<PathBuf> {
    refuse_game_folder(root, game_dir)?;
    let ini = root.join(INI_NAME);
    let original = fs::read(&ini).with_context(|| format!("reading {}", ini.display()))?;
    let text = String::from_utf8(original.clone()).context("OptiScaler.ini is not UTF-8")?;

    let backup_dir = root.join(BACKUP_DIR);
    fs::create_dir_all(&backup_dir).with_context(|| format!("creating {}", backup_dir.display()))?;
    let backup = backup_dir.join(format!("OptiScaler.ini.{}.bak", unix_secs()));
    fs::write(&backup, &original).with_context(|| format!("writing {}", backup.display()))?;
    if fs::read(&backup).ok().as_deref() != Some(original.as_slice()) {
        bail!("backup {} could not be verified; OptiScaler.ini left unchanged", backup.display());
    }

    let updated = with_nr_enabled(&text, enable);
    let tmp = root.join(format!("{INI_NAME}.legend-tmp"));
    fs::write(&tmp, updated.as_bytes()).with_context(|| format!("writing {}", tmp.display()))?;
    fs::rename(&tmp, &ini).with_context(|| format!("replacing {}", ini.display()))?;
    Ok(backup)
}

/// The ini text with `[DlssNr] Enabled` set; every other byte is kept.
fn with_nr_enabled(text: &str, enable: bool) -> String {
    let value = if enable { "true" } else { "false" };
    let newline = if text.contains("\r\n") { "\r\n" } else { "\n" };
    let mut lines: Vec<String> = text.split_inclusive('\n').map(str::to_owned).collect();

    let mut in_nr = false;
    let mut header: Option<usize> = None;
    let mut section_end: Option<usize> = None;
    for (i, raw) in lines.iter().enumerate() {
        let line = raw.trim();
        if let Some(name) = line.strip_prefix('[').and_then(|l| l.strip_suffix(']')) {
            if in_nr {
                section_end = Some(i);
                break;
            }
            in_nr = name.trim().eq_ignore_ascii_case("DlssNr");
            if in_nr {
                header = Some(i);
            }
            continue;
        }
        if in_nr
            && !line.starts_with(';')
            && let Some((key, _)) = line.split_once('=')
            && key.trim().eq_ignore_ascii_case("Enabled")
        {
            let indent_len = raw.len() - raw.trim_start().len();
            let indent = &raw[..indent_len];
            let key_text = raw.trim_start().split('=').next().unwrap_or("Enabled");
            let ending = if raw.ends_with("\r\n") {
                "\r\n"
            } else if raw.ends_with('\n') {
                "\n"
            } else {
                ""
            };
            lines[i] = format!("{indent}{key_text}={value}{ending}");
            return lines.concat();
        }
    }

    match header {
        Some(h) => {
            let at = section_end.unwrap_or(lines.len());
            let _ = h;
            if at > 0 && !lines[at - 1].ends_with('\n') {
                lines[at - 1].push_str(newline);
            }
            lines.insert(at, format!("Enabled={value}{newline}"));
            lines.concat()
        }
        None => {
            let mut out = lines.concat();
            if !out.is_empty() && !out.ends_with('\n') {
                out.push_str(newline);
            }
            out.push_str(&format!("{newline}[DlssNr]{newline}Enabled={value}{newline}"));
            out
        }
    }
}

fn unix_secs() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map_or(0, |d| d.as_secs())
}

/// One download link the launcher can offer.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ModLink {
    pub name: &'static str,
    pub url: &'static str,
    /// Not from NVIDIA or the OptiScaler project itself.
    pub third_party: bool,
}

pub const LINK_DLSS: ModLink = ModLink {
    name: "NVIDIA DLSS",
    url: crate::config::NVIDIA_DLSS_URL,
    third_party: false,
};
pub const LINK_STREAMLINE: ModLink = ModLink {
    name: "NVIDIA Streamline",
    url: crate::config::NVIDIA_STREAMLINE_URL,
    third_party: false,
};
pub const LINK_OPTISCALER: ModLink = ModLink {
    name: "OptiScaler",
    url: "https://github.com/optiscaler/OptiScaler/releases",
    third_party: false,
};
pub const LINK_DLSS_UNLOCKED: ModLink = ModLink {
    name: "dlss-unlocked",
    url: "https://github.com/ShyVortex/dlss-unlocked/releases",
    third_party: true,
};
pub const LINK_NUKEM: ModLink = ModLink {
    name: "dlssg-to-fsr3",
    url: "https://github.com/Nukem9/dlssg-to-fsr3/releases",
    third_party: true,
};

/// Links matched to the detected GPU. NVIDIA DLSS / Streamline only appear
/// while they are missing; OptiScaler links only while OptiScaler is absent,
/// but for the build its Neural Rendering switch asks for.
pub fn recommended_links(hw: &HardwareProbe, opti: &OptiScan) -> Vec<ModLink> {
    let mut out = Vec::new();
    let nvidia = hw.gpu_vendor == GpuVendor::Nvidia;
    let arch = hw.nvidia_arch();
    if is_rtx(hw) && !hw.dlss_present {
        out.push(LINK_DLSS);
    }
    if nvidia
        && matches!(arch, NvidiaArch::Blackwell | NvidiaArch::Ada)
        && (!hw.streamline_present || !hw.dlss_fg_present)
    {
        out.push(LINK_STREAMLINE);
    }
    if opti.present() {
        if opti.nr_block(hw) == Some(NrBlock::NeedsFork) {
            out.push(LINK_DLSS_UNLOCKED);
        }
        return out;
    }
    out.push(LINK_OPTISCALER);
    match (hw.gpu_vendor, arch) {
        (GpuVendor::Nvidia, NvidiaArch::Blackwell | NvidiaArch::Ada) => out.push(LINK_DLSS_UNLOCKED),
        (GpuVendor::Nvidia, NvidiaArch::AmpereTuring) => {
            out.push(LINK_DLSS_UNLOCKED);
            out.push(LINK_NUKEM);
        }
        (GpuVendor::Amd | GpuVendor::Intel, _) => out.push(LINK_DLSS_UNLOCKED),
        _ => {}
    }
    out
}

/// NVIDIA's display driver version (hundredths) from the DXGI user-mode driver
/// version of the NVIDIA adapter with the most dedicated memory.
#[cfg(windows)]
pub fn detect_nvidia_driver() -> Option<u32> {
    use windows::Win32::Graphics::Dxgi::{CreateDXGIFactory1, IDXGIDevice, IDXGIFactory1};
    use windows::core::Interface;

    // SAFETY: plain DXGI factory / adapter queries; every COM object is released on drop.
    unsafe {
        let factory: IDXGIFactory1 = CreateDXGIFactory1().ok()?;
        let mut best: Option<(usize, i64)> = None;
        for index in 0..16u32 {
            let Ok(adapter) = factory.EnumAdapters1(index) else {
                break;
            };
            let Ok(desc) = adapter.GetDesc1() else {
                continue;
            };
            if desc.VendorId != 0x10DE {
                continue;
            }
            let Ok(umd) = adapter.CheckInterfaceSupport(&IDXGIDevice::IID) else {
                continue;
            };
            if best.is_none_or(|(mem, _)| desc.DedicatedVideoMemory > mem) {
                best = Some((desc.DedicatedVideoMemory, umd));
            }
        }
        best.map(|(_, umd)| nvidia_umd_to_hundredths(umd as u64))
    }
}

#[cfg(not(windows))]
pub fn detect_nvidia_driver() -> Option<u32> {
    None
}

/// `32.0.15.9649` -> `59649` (596.49): NVIDIA's version is the last digit of
/// the third part followed by the fourth part.
pub fn nvidia_umd_to_hundredths(version: u64) -> u32 {
    let third = (version >> 16) & 0xFFFF;
    let fourth = version & 0xFFFF;
    ((third % 10) * 10_000 + fourth) as u32
}

#[cfg(test)]
mod tests {
    use super::*;

    fn temp_root(tag: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("legend-opti-{tag}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn fake_proxy(path: &Path) {
        let mut bytes = vec![0u8; 4096];
        bytes.extend_from_slice(b"...OptiScaler v0.9.5...");
        bytes.extend_from_slice(&[0u8; 512]);
        fs::write(path, bytes).unwrap();
    }

    const INI: &str = "[FrameGen]\r\n; Enables Frame Generation\r\nEnabled=auto\r\nFGOutput=fsrfg\r\n\r\n[DlssNr]\r\nSkinProtection=false\r\n; Enabled=true in a comment must not count\r\nEnabled=auto\r\nPreload=auto\r\n\r\n[Log]\r\nLogLevel=2\r\n";

    #[test]
    fn umd_version_maps_to_nvidia_driver_numbers() {
        let v = |a: u64, b: u64, c: u64, d: u64| (a << 48) | (b << 32) | (c << 16) | d;
        assert_eq!(nvidia_umd_to_hundredths(v(32, 0, 15, 9649)), 59_649);
        assert_eq!(nvidia_umd_to_hundredths(v(32, 0, 16, 1088)), NR_MIN_DRIVER);
        assert_eq!(nvidia_umd_to_hundredths(v(32, 0, 16, 1664)), NR_RECOMMENDED_DRIVER);
        assert_eq!(driver_label(59_649), "596.49");
        assert_eq!(driver_label(61_088), "610.88");
    }

    #[test]
    fn ini_flags_read_optifg_and_neural_rendering_and_ignore_comments() {
        let flags = read_ini_flags(INI);
        assert_eq!(flags, IniFlags { optifg_on: false, nr_section: true, nr_enabled: false });
        let on = INI.replace("Enabled=auto\r\nFGOutput", "Enabled=true\r\nFGOutput").replace(
            "Enabled=auto\r\nPreload",
            "Enabled=true\r\nPreload",
        );
        let flags = read_ini_flags(&on);
        assert!(flags.optifg_on && flags.nr_enabled);
        assert!(read_ini_flags("[FrameGen]\nFGType=optifg\n").optifg_on);
        assert!(!read_ini_flags("[FrameGen]\nFGType=nofg\n").optifg_on);
    }

    #[test]
    fn nr_switch_changes_only_its_own_line_and_keeps_a_verified_backup() {
        let root = temp_root("nr");
        fs::write(root.join(INI_NAME), INI).unwrap();
        let backup = set_nr_enabled(&root, true, None).unwrap();
        assert_eq!(fs::read_to_string(&backup).unwrap(), INI);
        let after = fs::read_to_string(root.join(INI_NAME)).unwrap();
        assert_eq!(
            after,
            INI.replace("Enabled=auto\r\nPreload", "Enabled=true\r\nPreload"),
            "only [DlssNr] Enabled may change"
        );
        assert!(read_ini_flags(&after).nr_enabled);
        assert!(!read_ini_flags(&after).optifg_on);

        set_nr_enabled(&root, false, None).unwrap();
        assert!(!read_ini_flags(&fs::read_to_string(root.join(INI_NAME)).unwrap()).nr_enabled);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn nr_switch_adds_the_key_or_section_when_missing() {
        assert_eq!(with_nr_enabled("[DlssNr]\nPreload=auto\n[Log]\n", true), "[DlssNr]\nPreload=auto\nEnabled=true\n[Log]\n");
        assert_eq!(with_nr_enabled("[Log]\r\nLogLevel=2", false), "[Log]\r\nLogLevel=2\r\n\r\n[DlssNr]\r\nEnabled=false\r\n");
    }

    #[test]
    fn scan_toggle_and_conflicts_never_touch_the_game_folder() {
        let root = temp_root("scan");
        let game = temp_root("game");
        fake_proxy(&root.join("dxgi.dll"));
        fs::write(root.join(INI_NAME), INI).unwrap();
        fs::write(root.join("D3D12Core.dll"), b"foreign").unwrap();
        fs::create_dir_all(root.join("dlss")).unwrap();
        fs::write(root.join("dlss").join(INI_NAME), INI).unwrap();
        fs::write(root.join("nvngx.dll_dlssnr.dll"), b"nr").unwrap();
        fs::write(game.join(INI_NAME), INI).unwrap();
        // A non-OptiScaler dxgi.dll (ReShade, ...) in the game folder is not OptiScaler.
        fs::write(game.join("winmm.dll"), b"reshade").unwrap();

        let scan1 = scan(&root, Some(&game), Some(59_649));
        assert_eq!(scan1.state, OptiState::Active);
        assert_eq!(scan1.proxy.as_deref(), Some("dxgi.dll"));
        assert_eq!(scan1.variant, OptiVariant::NeuralRendering);
        assert!(scan1.foreign_d3d12core.is_some());
        assert_eq!(scan1.misplaced.len(), 2);
        assert!(scan1.nr_runtime_misplaced.is_some() && !scan1.nr_runtime_present);
        assert_eq!(scan1.conflict_count(), 3);
        let nvidia = card("NVIDIA GeForce RTX 4080", GpuVendor::Nvidia);
        assert_eq!(scan1.nr_block(&nvidia), Some(NrBlock::DriverTooOld(59_649)));

        set_enabled(&root, "dxgi.dll", false, Some(&game)).unwrap();
        assert!(root.join("dxgi.dll.legend-off").is_file() && !root.join("dxgi.dll").exists());
        assert_eq!(scan(&root, Some(&game), None).state, OptiState::Parked);
        set_enabled(&root, "dxgi.dll", true, Some(&game)).unwrap();
        assert_eq!(scan(&root, Some(&game), None).state, OptiState::Active);
        assert_eq!(fs::read_to_string(root.join(INI_NAME)).unwrap(), INI, "toggling keeps the ini");

        let parked = park_foreign_d3d12core(&root, Some(&game)).unwrap();
        assert!(parked.is_file() && !root.join("D3D12Core.dll").exists());

        // The game folder is read-only: every write refuses it.
        assert!(set_enabled(&game, "dxgi.dll", false, Some(&game)).is_err());
        assert!(set_nr_enabled(&game, true, Some(&game)).is_err());
        assert!(park_foreign_d3d12core(&game, Some(&game)).is_err());
        assert_eq!(fs::read_to_string(game.join(INI_NAME)).unwrap(), INI);

        let _ = fs::remove_dir_all(&root);
        let _ = fs::remove_dir_all(&game);
    }

    fn card(name: &str, vendor: GpuVendor) -> HardwareProbe {
        HardwareProbe { gpu_name: name.to_owned(), gpu_vendor: vendor, ..HardwareProbe::default() }
    }

    /// Two proxy DLLs at once are both loaded: found, named and counted, and "off" parks both.
    #[test]
    fn every_active_proxy_is_found_and_turned_off() {
        let root = temp_root("several");
        let found = |scan: &OptiScan| (scan.state, scan.proxy.clone(), scan.active_proxies.len(), scan.conflict_count());
        let name = |n: &str| Some(n.to_owned());
        assert_eq!(found(&scan(&root, None, None)), (OptiState::Absent, None, 0, 0));

        fake_proxy(&root.join("version.dll"));
        assert_eq!(found(&scan(&root, None, None)), (OptiState::Active, name("version.dll"), 1, 1));

        fake_proxy(&root.join("dxgi.dll"));
        fs::write(root.join("winmm.dll"), b"another mod").unwrap();
        let both = scan(&root, None, None);
        assert_eq!(both.active_proxies, ["dxgi.dll", "version.dll"]);
        assert_eq!(found(&both), (OptiState::Active, name("dxgi.dll"), 2, 2));
        assert!(both.several_active());

        turn_off(&root, &both, None).unwrap();
        let off = scan(&root, None, None);
        assert_eq!(found(&off), (OptiState::Parked, name("dxgi.dll"), 0, 0));
        assert!(root.join("version.dll.legend-off").is_file() && root.join("winmm.dll").is_file());

        set_enabled(&root, off.proxy.as_deref().unwrap(), true, None).unwrap();
        assert_eq!(found(&scan(&root, None, None)), (OptiState::Active, name("dxgi.dll"), 1, 0));
        let _ = fs::remove_dir_all(&root);
    }

    /// Turning off is all or none: a proxy that cannot be parked leaves every other one active.
    #[test]
    fn a_turn_off_that_cannot_park_every_proxy_parks_none() {
        let root = temp_root("all-or-none");
        fake_proxy(&root.join("dxgi.dll"));
        fake_proxy(&root.join("winmm.dll"));
        let both = scan(&root, None, None);
        assert_eq!(both.active_proxies, ["dxgi.dll", "winmm.dll"]);
        let active = || scan(&root, None, None).active_proxies;

        // Something already lies where the second would be parked.
        fs::write(root.join("winmm.dll.legend-off"), b"left over").unwrap();
        let e = turn_off(&root, &both, None).unwrap_err();
        assert!(format!("{e:#}").contains("winmm.dll.legend-off"), "{e:#}");
        assert_eq!(active(), ["dxgi.dll", "winmm.dll"]);
        fs::remove_file(root.join("winmm.dll.legend-off")).unwrap();

        // Since the scan another mod's DLL took the name.
        fs::write(root.join("winmm.dll"), b"another mod").unwrap();
        assert!(turn_off(&root, &both, None).is_err());
        assert_eq!(active(), ["dxgi.dll"]);
        assert!(!root.join("dxgi.dll.legend-off").exists());
        fake_proxy(&root.join("winmm.dll"));

        // The second rename fails: the first is put back.
        let failing_second = |from: &Path, to: &Path| {
            if from.ends_with("winmm.dll") {
                Err(std::io::Error::from(std::io::ErrorKind::PermissionDenied))
            } else {
                fs::rename(from, to)
            }
        };
        let e = turn_off_with(&root, &both, None, failing_second).unwrap_err();
        assert!(format!("{e:#}").contains("nothing was changed"), "{e:#}");
        assert_eq!(active(), ["dxgi.dll", "winmm.dll"]);

        // And where that fails too, the error says what is left parked.
        let only_forward = |from: &Path, to: &Path| {
            if from.ends_with("winmm.dll") || to.ends_with("dxgi.dll") {
                Err(std::io::Error::from(std::io::ErrorKind::PermissionDenied))
            } else {
                fs::rename(from, to)
            }
        };
        let e = turn_off_with(&root, &both, None, only_forward).unwrap_err();
        assert!(format!("{e:#}").contains("partly off") && format!("{e:#}").contains("dxgi.dll.legend-off"), "{e:#}");
        assert_eq!(active(), ["winmm.dll"]);

        // Inside the game folder nothing is touched.
        let in_game = scan(&root, None, None);
        assert!(turn_off(&root, &in_game, Some(&root)).is_err());
        assert_eq!(active(), ["winmm.dll"]);
        let _ = fs::remove_dir_all(&root);
    }

    /// The warning about `version.dll` is for an OptiScaler that is active under that name: not for
    /// a parked one, another name, or another mod's `version.dll`.
    #[test]
    fn only_an_active_optiscaler_named_version_dll_is_warned_of() {
        let root = temp_root("version");
        let risky = || scan(&root, None, None).risky_proxy_active();
        fs::write(root.join("version.dll"), b"another mod").unwrap();
        fake_proxy(&root.join("dxgi.dll"));
        assert!(!risky());
        fake_proxy(&root.join("version.dll"));
        assert!(risky(), "also beside another active one");
        turn_off(&root, &scan(&root, None, None), None).unwrap();
        assert!(!risky() && root.join("version.dll.legend-off").is_file());
        set_enabled(&root, "version.dll", true, None).unwrap();
        assert!(risky());
        let _ = fs::remove_dir_all(&root);
    }

    /// Every class of card without OptiScaler, with the official build and with the one for
    /// Neural Rendering, and with 0, 1 or 2 active proxies: which links, and what blocks the
    /// Neural Rendering switch.
    #[test]
    fn links_match_the_gpu_and_mark_third_party_mods() {
        let names = |links: Vec<ModLink>| links.iter().map(|l| l.name).collect::<Vec<_>>();
        const DLSS: &str = "NVIDIA DLSS";
        const SL: &str = "NVIDIA Streamline";
        const OPTI: &str = "OptiScaler";
        const FORK: &str = "dlss-unlocked";
        const NUKEM: &str = "dlssg-to-fsr3";
        let (nv, amd, intel) = (GpuVendor::Nvidia, GpuVendor::Amd, GpuVendor::Intel);
        // (card, NVIDIA's files that are missing, OptiScaler's links while it is absent, RTX)
        let cards: [(&str, GpuVendor, &[&str], &[&str], bool); 6] = [
            ("NVIDIA GeForce RTX 5080", nv, &[DLSS, SL], &[OPTI, FORK], true),
            ("NVIDIA GeForce RTX 4080", nv, &[DLSS, SL], &[OPTI, FORK], true),
            ("NVIDIA GeForce RTX 3060 Ti", nv, &[DLSS], &[OPTI, FORK, NUKEM], true),
            ("NVIDIA GeForce GTX 1660", nv, &[], &[OPTI], false),
            ("AMD Radeon RX 7600", amd, &[], &[OPTI, FORK], false),
            ("Intel(R) Arc(TM) B580 Graphics", intel, &[], &[OPTI, FORK], false),
        ];
        for (gpu, vendor, missing, offered, rtx) in cards {
            let hw = card(gpu, vendor);
            let absent = OptiScan::default();
            assert_eq!(names(recommended_links(&hw, &absent)), [missing, offered].concat(), "{gpu}");

            for active in 0..=2usize {
                let proxies: Vec<String> = PROXY_NAMES[..active].iter().map(|p| (*p).to_owned()).collect();
                let official = OptiScan {
                    state: if active == 0 { OptiState::Parked } else { OptiState::Active },
                    proxy: Some("dxgi.dll".to_owned()),
                    active_proxies: proxies,
                    ini: Some(PathBuf::from(INI_NAME)),
                    nr_runtime_present: true,
                    ..OptiScan::default()
                };
                assert_eq!(official.conflict_count(), usize::from(active == 2));
                let block = if rtx { NrBlock::NeedsFork } else { NrBlock::NotNvidia };
                assert_eq!(official.nr_block(&hw), Some(block), "{gpu}, {active} active");
                let fork: &[&str] = if rtx { &[FORK] } else { &[] };
                assert_eq!(names(recommended_links(&hw, &official)), [missing, fork].concat(), "{gpu}, {active} active");

                let with_nr = OptiScan { nr_supported: true, ..official };
                assert_eq!(with_nr.nr_block(&hw), (!rtx).then_some(NrBlock::NotNvidia), "{gpu}, {active} active");
                assert_eq!(names(recommended_links(&hw, &with_nr)), missing, "{gpu}, {active} active");
            }
        }

        let full = HardwareProbe { dlss_present: true, dlss_fg_present: true, streamline_present: true, ..card("NVIDIA GeForce RTX 4080", nv) };
        let third: Vec<bool> = [LINK_DLSS_UNLOCKED, LINK_NUKEM, LINK_OPTISCALER, LINK_DLSS]
            .iter()
            .map(|l| l.third_party)
            .collect();
        assert_eq!(third, [true, true, false, false]);
        assert!(recommended_links(&full, &OptiScan::default()).iter().all(|l| l.url.starts_with("https://github.com/")));
    }
}
