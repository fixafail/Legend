// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! DLSS Ray Reconstruction in the launcher: an experimental switch, off by default, that the next
//! start of the game takes (`LARP_RR=on`), and only where `nvngx_dlssd.dll` is there: without it the
//! game is not asked, so DLSS Super Resolution runs and the title is not patched. That has to be
//! decided here, because NVIDIA's newer drivers bring a library of their own (`ngx-builtins`,
//! 310.9.0 with driver 621.47) that NGX takes where the folder has none. Without an RTX card or on a
//! driver that refuses it the game does the same by itself (`larp_gpu::rr`). Legend ships no NVIDIA
//! library.

use crate::config::LauncherConfig;
use crate::settings_ini::GraphicsSettings;
use crate::system_probe::{HardwareProbe, NvidiaArch};

/// NVIDIA's Ray Reconstruction library, which the player adds.
pub const LIBRARY: &str = "nvngx_dlssd.dll";

/// Whether [`LIBRARY`] is where the game looks for DLSS's libraries: in the DLSS folder or beside
/// the program.
pub fn library_present(cfg: &LauncherConfig) -> bool {
    let beside = cfg.resolved_runtime_root();
    cfg.resolved_dlss_dir().into_iter().chain([beside]).any(|dir| dir.join(LIBRARY).is_file())
}

/// What the launcher can tell about the next start, the first that applies.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RrState {
    /// Not an NVIDIA RTX card.
    NeedsRtx,
    /// Another upscaler than DLSS is chosen, or the DLSS library is missing.
    NeedsDlss,
    /// [`LIBRARY`] is not where the game looks for it.
    FileMissing,
    Ready,
}

pub fn state(hw: &HardwareProbe, gfx: &GraphicsSettings) -> RrState {
    if hw.nvidia_arch() == NvidiaArch::Other {
        RrState::NeedsRtx
    } else if !dlss_chosen(gfx) || !hw.dlss_present {
        RrState::NeedsDlss
    } else if !hw.dlss_rr_present {
        RrState::FileMissing
    } else {
        RrState::Ready
    }
}

/// Whether the settings ask for DLSS as the upscaler. `default` is DLSS wherever it is ready.
pub fn dlss_chosen(gfx: &GraphicsSettings) -> bool {
    matches!(gfx.upscaler.trim().to_ascii_lowercase().as_str(), "" | "default" | "dlss")
}

/// The variable the game takes the switch from.
pub const VARIABLE: &str = "LARP_RR";

/// Whether the game is started with it: where the switch is on and the card beside it says
/// [`RrState::Ready`].
pub fn wanted(cfg: &LauncherConfig, hw: &HardwareProbe, gfx: &GraphicsSettings) -> bool {
    cfg.ray_reconstruction && state(hw, gfx) == RrState::Ready
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::system_probe::GpuVendor;

    fn rtx() -> HardwareProbe {
        HardwareProbe {
            gpu_name: "NVIDIA GeForce RTX 4080".to_owned(),
            gpu_vendor: GpuVendor::Nvidia,
            dlss_present: true,
            dlss_rr_present: true,
            ..HardwareProbe::default()
        }
    }

    fn upscaler(name: &str) -> GraphicsSettings {
        GraphicsSettings { upscaler: name.to_owned(), ..GraphicsSettings::default() }
    }

    #[test]
    fn the_state_names_the_first_thing_missing() {
        for name in ["dlss", "DLSS", "default", ""] {
            assert_eq!(state(&rtx(), &upscaler(name)), RrState::Ready, "{name}");
        }
        for name in ["fsr", "off", "ditto"] {
            assert_eq!(state(&rtx(), &upscaler(name)), RrState::NeedsDlss, "{name}");
        }
        let without = HardwareProbe { dlss_rr_present: false, ..rtx() };
        assert_eq!(state(&without, &upscaler("dlss")), RrState::FileMissing);
        let no_dlss = HardwareProbe { dlss_present: false, ..rtx() };
        assert_eq!(state(&no_dlss, &upscaler("dlss")), RrState::NeedsDlss);
        for (name, vendor) in [("NVIDIA GeForce GTX 1660", GpuVendor::Nvidia), ("AMD Radeon RX 7900 XTX", GpuVendor::Amd)] {
            let hw = HardwareProbe { gpu_name: name.to_owned(), gpu_vendor: vendor, ..rtx() };
            assert_eq!(state(&hw, &upscaler("dlss")), RrState::NeedsRtx, "{name}");
        }
    }

    #[test]
    fn the_game_is_told_only_where_the_switch_is_on_and_the_card_says_ready() {
        let dir = std::env::temp_dir().join(format!("legend-rr-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let file = dir.join(LIBRARY);
        std::fs::write(&file, b"test").unwrap();
        let dlss_path = dir.to_string_lossy().into_owned();

        // Off by default, also for a settings file from before the switch.
        assert!(!LauncherConfig::default().ray_reconstruction);
        let old: LauncherConfig = serde_json::from_str(r#"{"hdr10":true}"#).unwrap();
        assert!(old.hdr10 && !old.ray_reconstruction);
        let old = LauncherConfig { dlss_path: dlss_path.clone(), ..old };
        assert!(library_present(&old));
        assert!(!wanted(&old, &rtx(), &upscaler("dlss")));

        let on = LauncherConfig { ray_reconstruction: true, dlss_path, ..LauncherConfig::default() };
        let kept: LauncherConfig = serde_json::from_str(&serde_json::to_string(&on).unwrap()).unwrap();
        assert!(kept.ray_reconstruction);
        assert!(wanted(&kept, &rtx(), &upscaler("dlss")) && wanted(&kept, &rtx(), &upscaler("default")));
        assert!(!wanted(&kept, &rtx(), &upscaler("fsr")) && !wanted(&kept, &rtx(), &upscaler("off")));
        // A switch left on from before, with DLSS itself gone since, or another card in the PC.
        assert!(!wanted(&kept, &HardwareProbe { dlss_present: false, ..rtx() }, &upscaler("dlss")));
        let amd = HardwareProbe { gpu_name: "AMD Radeon RX 7900 XTX".to_owned(), gpu_vendor: GpuVendor::Amd, ..rtx() };
        assert!(!wanted(&kept, &amd, &upscaler("dlss")));

        // Without the library the game is not asked, also where the driver has one of its own.
        std::fs::remove_file(&file).unwrap();
        assert!(!library_present(&kept));
        assert!(!wanted(&kept, &HardwareProbe { dlss_rr_present: library_present(&kept), ..rtx() }, &upscaler("dlss")));
        std::fs::remove_dir_all(&dir).unwrap();
    }
}
