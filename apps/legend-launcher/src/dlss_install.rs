// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! NVIDIA's DLSS libraries: which of them the card can use and which are missing, and their
//! download from NVIDIA's own GitHub repository. Legend ships none of them. Nothing is fetched
//! before the player has accepted NVIDIA's licence and asked for it, and a file only gets into the
//! DLSS folder if it is, byte for byte, the one of the release named in [`TAG`].

use std::fs::{self, File};
use std::io::Write;
use std::path::Path;

use anyhow::{Context, Result, ensure};

use crate::system_probe::{HardwareProbe, NvidiaArch};
use crate::updater::{probe_dir_writable, verify_sha256};

/// The release of NVIDIA's DLSS SDK the sizes and digests below are from (commit 9981c635).
pub const TAG: &str = "v310.9.16";

/// One library as it is in [`TAG`], signed by NVIDIA Corporation.
#[derive(Debug, PartialEq, Eq)]
pub struct Library {
    pub name: &'static str,
    pub title: &'static str,
    pub size: u64,
    sha256: &'static str,
}

pub static SUPER_RESOLUTION: Library = Library {
    name: "nvngx_dlss.dll",
    title: "DLSS Super Resolution",
    size: 58_956_912,
    sha256: "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e",
};

pub static RAY_RECONSTRUCTION: Library = Library {
    name: crate::ray_reconstruction::LIBRARY,
    title: "DLSS Ray Reconstruction",
    size: 48_343_664,
    sha256: "b49435ae346f227feafe7bbe937d88277ea0ee7323975ec06488f377fdb46cee",
};

pub static FRAME_GENERATION: Library = Library {
    name: "nvngx_dlssg.dll",
    title: "DLSS Frame Generation",
    size: 7_506_544,
    sha256: "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7",
};

pub static ALL: [&Library; 3] = [&SUPER_RESOLUTION, &RAY_RECONSTRUCTION, &FRAME_GENERATION];

impl Library {
    pub fn url(&self) -> String {
        format!("https://raw.githubusercontent.com/NVIDIA/DLSS/{TAG}/lib/Windows_x86_64/rel/{}", self.name)
    }

    pub fn present(&self, hw: &HardwareProbe) -> bool {
        match self.name {
            n if n == SUPER_RESOLUTION.name => hw.dlss_present,
            n if n == RAY_RECONSTRUCTION.name => hw.dlss_rr_present,
            _ => hw.dlss_fg_present,
        }
    }

    /// Whether this card can use it: Frame Generation needs an RTX 40 or 50, the others any RTX.
    pub fn usable(&self, hw: &HardwareProbe) -> bool {
        match hw.nvidia_arch() {
            NvidiaArch::Ada | NvidiaArch::Blackwell => true,
            NvidiaArch::AmpereTuring => *self != FRAME_GENERATION,
            NvidiaArch::Other => false,
        }
    }

    pub fn missing(&self, hw: &HardwareProbe) -> bool {
        self.usable(hw) && !self.present(hw)
    }
}

pub fn licence_url() -> String {
    format!("https://github.com/NVIDIA/DLSS/blob/{TAG}/LICENSE.txt")
}

/// What the card can use and does not have.
pub fn missing(hw: &HardwareProbe) -> Vec<&'static Library> {
    ALL.into_iter().filter(|library| library.missing(hw)).collect()
}

/// Where the download is.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum InstallStep {
    Idle,
    /// The `nth` of `of` files is on its way.
    Fetching { nth: usize, of: usize, library: &'static Library },
    Done,
    Failed(String),
}

/// Gets `files` one after the other with `fetch(nth, file)` and puts each into `folder` once it is
/// proven. Stops at the first that fails; the ones before it stay, they are whole.
pub fn install(
    files: &[&'static Library],
    folder: &Path,
    mut fetch: impl FnMut(usize, &'static Library) -> Result<Vec<u8>>,
) -> Result<()> {
    // Before the first of a hundred megabytes, not after it.
    probe_dir_writable(folder)?;
    for (i, library) in files.iter().enumerate() {
        let bytes = fetch(i + 1, library).with_context(|| library.name)?;
        store(library, &bytes, folder)?;
    }
    Ok(())
}

/// Puts `bytes` into `folder` as `library`, if they are exactly that.
fn store(library: &Library, bytes: &[u8], folder: &Path) -> Result<()> {
    let name = library.name;
    ensure!(bytes.len() as u64 == library.size, "{name}: {} bytes instead of {}", bytes.len(), library.size);
    verify_sha256(bytes, library.sha256).context(name)?;

    let (target, partial) = (folder.join(name), folder.join(format!("{name}.tmp")));
    let put = || -> std::io::Result<()> {
        let mut file = File::create(&partial)?;
        file.write_all(bytes)?;
        file.sync_all()?;
        drop(file);
        // One the player put there in the meantime is theirs.
        if target.exists() { fs::remove_file(&partial) } else { fs::rename(&partial, &target) }
    };
    put().inspect_err(|_| _ = fs::remove_file(&partial)).with_context(|| format!("writing {}", target.display()))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::system_probe::GpuVendor;
    use crate::updater::{is_sha256_hex, sha256_hex, validate_github_https_url};

    fn card(name: &str, vendor: GpuVendor, [sr, rr, fg]: [bool; 3]) -> HardwareProbe {
        HardwareProbe {
            gpu_name: name.to_owned(),
            gpu_vendor: vendor,
            dlss_present: sr,
            dlss_rr_present: rr,
            dlss_fg_present: fg,
            ..HardwareProbe::default()
        }
    }

    #[test]
    fn only_what_the_card_can_use_and_does_not_have_is_missing() {
        let (sr, rr, fg) = (&SUPER_RESOLUTION, &RAY_RECONSTRUCTION, &FRAME_GENERATION);
        let nv = GpuVendor::Nvidia;
        for name in ["NVIDIA GeForce RTX 4080", "NVIDIA GeForce RTX 5060 Laptop GPU", "NVIDIA RTX 6000 Ada Generation"] {
            for (there, want) in [
                ([true, true, true], vec![]),
                ([false, true, true], vec![sr]),
                ([true, false, true], vec![rr]),
                ([true, true, false], vec![fg]),
                ([false, false, false], vec![sr, rr, fg]),
            ] {
                assert_eq!(missing(&card(name, nv, there)), want, "{name} {there:?}");
            }
        }
        for name in ["NVIDIA GeForce RTX 3060 Ti", "NVIDIA GeForce RTX 2060", "Quadro RTX 4000"] {
            assert!(missing(&card(name, nv, [true, true, false])).is_empty(), "{name}: no Frame Generation on it");
            assert_eq!(missing(&card(name, nv, [true, false, false])), [rr], "{name}");
            assert_eq!(missing(&card(name, nv, [false; 3])), [sr, rr], "{name}");
        }
        for (name, vendor) in [
            ("NVIDIA GeForce GTX 1660 SUPER", nv),
            ("AMD Radeon RX 7900 XTX", GpuVendor::Amd),
            ("Intel(R) Arc(TM) A770 Graphics", GpuVendor::Intel),
            ("", GpuVendor::Unknown),
        ] {
            assert!(missing(&card(name, vendor, [false; 3])).is_empty(), "{name}");
        }
    }

    #[test]
    fn the_files_are_nvidias_own_of_one_release() {
        for library in ALL {
            assert!(is_sha256_hex(library.sha256) && library.size > 1 << 20, "{}", library.name);
            let url = library.url();
            validate_github_https_url(&url).unwrap();
            assert!(url.contains("/NVIDIA/DLSS/v310.9.16/lib/Windows_x86_64/rel/") && url.ends_with(library.name), "{url}");
        }
        assert!(licence_url().starts_with("https://github.com/NVIDIA/DLSS/blob/v310.9.16/"));
    }

    /// Small stand-ins, so the rules can be tried without NVIDIA's files.
    const STAND_IN: Library = Library {
        name: "good.dll",
        title: "",
        size: 5,
        sha256: "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824",
    };
    static GOOD: Library = STAND_IN;
    static OTHER: Library = Library { name: "other.dll", ..STAND_IN };

    fn folder(name: &str) -> std::path::PathBuf {
        let dir = std::env::temp_dir().join(format!("legend-dlss-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        dir
    }

    fn files_in(dir: &Path) -> Vec<String> {
        let mut names: Vec<String> =
            fs::read_dir(dir).unwrap().map(|e| e.unwrap().file_name().to_string_lossy().into_owned()).collect();
        names.sort();
        names
    }

    #[test]
    fn a_file_that_is_not_the_pinned_one_never_gets_into_the_folder() {
        let dir = folder("refused");
        for (bytes, why) in [(&b"hell"[..], "4 bytes instead of 5"), (b"hello!", "6 bytes"), (b"hellO", "SHA-256 mismatch"), (b"", "0 bytes")] {
            let e = install(&[&GOOD], &dir, |_, _| Ok(bytes.to_vec())).unwrap_err();
            let said = format!("{e:#}");
            assert!(said.contains(why) && said.contains("good.dll"), "{said}");
            assert!(files_in(&dir).is_empty(), "{:?}", files_in(&dir));
        }
        // Offline: the file is named, and nothing is left behind.
        let e = install(&[&GOOD], &dir, |_, _| anyhow::bail!("err 12007")).unwrap_err();
        assert_eq!(format!("{e:#}"), "good.dll: err 12007");
        assert!(files_in(&dir).is_empty());
        fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn proven_files_are_installed_and_the_players_own_is_kept() {
        assert_eq!(sha256_hex(b"hello"), GOOD.sha256);
        // The folder is made, and the files come one after the other.
        let dir = folder("installed");
        let mut asked = Vec::new();
        install(&[&GOOD, &OTHER], &dir, |nth, library| {
            asked.push((nth, library.name));
            Ok(b"hello".to_vec())
        })
        .unwrap();
        assert_eq!(asked, [(1, "good.dll"), (2, "other.dll")]);
        assert_eq!(files_in(&dir), ["good.dll", "other.dll"]);
        assert_eq!(fs::read(dir.join("good.dll")).unwrap(), b"hello");

        // The second fails: the first stays, whole, and nothing half is there.
        fs::remove_dir_all(&dir).unwrap();
        let second = |nth: usize, _| Ok(if nth == 1 { b"hello".to_vec() } else { b"nope!".to_vec() });
        assert!(install(&[&GOOD, &OTHER], &dir, second).is_err());
        assert_eq!(files_in(&dir), ["good.dll"]);

        // What was there before, and what comes there during the download, is not replaced. A rest
        // of a run that was cut off is no hindrance.
        fs::write(dir.join("good.dll"), b"mine").unwrap();
        fs::write(dir.join("good.dll.tmp"), b"cut off").unwrap();
        install(&[&GOOD], &dir, |_, _| Ok(b"hello".to_vec())).unwrap();
        assert_eq!(fs::read(dir.join("good.dll")).unwrap(), b"mine");
        assert_eq!(files_in(&dir), ["good.dll"]);
        fs::remove_dir_all(&dir).unwrap();
    }

    /// The real files over the real way, into a folder of its own (about 115 MB): by hand.
    #[test]
    #[ignore = "downloads from NVIDIA's GitHub repository"]
    fn nvidias_files_come_as_pinned() {
        let dir = folder("real");
        install(&ALL, &dir, |_, library| crate::updater::download_from_github(&library.url(), Default::default())).unwrap();
        assert_eq!(files_in(&dir), ["nvngx_dlss.dll", "nvngx_dlssd.dll", "nvngx_dlssg.dll"]);
        fs::remove_dir_all(&dir).unwrap();
    }
}
