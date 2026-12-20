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
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex, MutexGuard, PoisonError};

use anyhow::{Context, Result, ensure};

use crate::system_probe::{HardwareProbe, NvidiaArch};
use crate::updater::{new_file, probe_dir_writable, verify_sha256};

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
    /// Every file asked for is there, the ones in `installed` as they are in [`TAG`]. Those in `kept`
    /// are others: somebody put them there in the meantime, and they were left as they are.
    Done { installed: Vec<&'static str>, kept: Vec<&'static str> },
    /// It stopped at a file; the ones in `installed` are there, whole.
    Failed { installed: Vec<&'static str>, why: String },
}

/// The download as the window and the thread that does it share it.
pub struct Work {
    state: Mutex<State>,
    /// Bytes of the file that is on its way.
    pub bytes: Arc<AtomicU64>,
    /// Whether files may still be put into the folder. Held while one is.
    open: Mutex<bool>,
}

struct State {
    step: InstallStep,
    /// The end of it has not been said yet ([`Work::news`]).
    news: bool,
}

impl Default for Work {
    fn default() -> Self {
        let state = Mutex::new(State { step: InstallStep::Idle, news: false });
        Self { state, bytes: Arc::default(), open: Mutex::new(true) }
    }
}

impl Work {
    fn state(&self) -> MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(PoisonError::into_inner)
    }

    pub fn step(&self) -> InstallStep {
        self.state().step.clone()
    }

    pub fn running(&self) -> bool {
        matches!(self.state().step, InstallStep::Fetching { .. })
    }

    /// Takes the work, unless somebody has it: the caller is the one to [`Self::run`] it.
    pub fn begin(&self, library: &'static Library, of: usize) -> bool {
        let mut state = self.state();
        if matches!(state.step, InstallStep::Fetching { .. }) {
            return false;
        }
        *state = State { step: InstallStep::Fetching { nth: 1, of, library }, news: false };
        self.bytes.store(0, Ordering::Relaxed);
        true
    }

    pub fn fetching(&self, nth: usize, of: usize, library: &'static Library) {
        self.bytes.store(0, Ordering::Relaxed);
        self.state().step = InstallStep::Fetching { nth, of, library };
    }

    /// What `work` came to, for [`Self::news`]: also if it panics, or the game could not be started
    /// any more for a download that is none.
    pub fn run(&self, work: impl FnOnce() -> InstallStep) {
        let end = std::panic::catch_unwind(std::panic::AssertUnwindSafe(work))
            .unwrap_or_else(|_| InstallStep::Failed { installed: Vec::new(), why: "internal error".to_owned() });
        *self.state() = State { step: end, news: true };
    }

    /// What it came to, once.
    pub fn news(&self) -> Option<InstallStep> {
        let mut state = self.state();
        std::mem::take(&mut state.news).then(|| state.step.clone())
    }

    /// What the last one came to is old news, if it was said. One still running is not.
    pub fn forget(&self) {
        let mut state = self.state();
        if !state.news && !matches!(state.step, InstallStep::Fetching { .. }) {
            state.step = InstallStep::Idle;
        }
    }

    /// The launcher closes: no file is put into the folder after this, and none is half there. Waits
    /// for the one that is being written, not for a download.
    pub fn close(&self) {
        *self.open.lock().unwrap_or_else(PoisonError::into_inner) = false;
    }

    /// Gets `files` one after the other with `fetch(nth, file)` and puts each into `folder` once it
    /// is proven. Stops at the first that fails; the ones before it stay, they are whole. `allowed`
    /// says whether the folder may be written to at all; nothing is created where it does not.
    pub fn install(
        &self,
        files: &[&'static Library],
        folder: &Path,
        allowed: impl Fn(&Path) -> Result<()>,
        mut fetch: impl FnMut(usize, &'static Library) -> Result<Vec<u8>>,
    ) -> InstallStep {
        let (mut installed, mut kept) = (Vec::new(), Vec::new());
        let mut all = || -> Result<()> {
            allowed(folder)?;
            // Before the first of a hundred megabytes, not after it.
            probe_dir_writable(folder)?;
            let _alone = alone_in(folder)?;
            for (i, &library) in files.iter().enumerate() {
                // Another launcher may have been faster.
                let there = match judge(library, folder)? {
                    Some(there) => there,
                    None => {
                        let bytes = fetch(i + 1, library).with_context(|| library.name)?;
                        let open = self.open.lock().unwrap_or_else(PoisonError::into_inner);
                        ensure!(*open, "the launcher was closed");
                        // A minute later the folder may be another one.
                        allowed(folder)?;
                        store(library, &bytes, folder)?
                    }
                };
                match there {
                    There::Ours => installed.push(library.name),
                    There::Other => kept.push(library.name),
                }
            }
            Ok(())
        };
        match all() {
            Ok(()) => InstallStep::Done { installed, kept },
            Err(e) => InstallStep::Failed { installed, why: format!("{e:#}") },
        }
    }
}

/// A file that is in the folder.
#[derive(Debug, PartialEq, Eq)]
enum There {
    /// The one of [`TAG`], byte for byte.
    Ours,
    /// Another: the player's, and left as it is.
    Other,
}

fn judge(library: &Library, folder: &Path) -> Result<Option<There>> {
    let target = folder.join(library.name);
    if !target.try_exists().with_context(|| format!("reading {}", target.display()))? {
        return Ok(None);
    }
    let same = fs::metadata(&target).is_ok_and(|m| m.len() == library.size)
        && fs::read(&target).is_ok_and(|bytes| verify_sha256(&bytes, library.sha256).is_ok());
    Ok(Some(if same { There::Ours } else { There::Other }))
}

/// One install at a time in a folder, whichever launcher does it: a file that was not there before
/// and is gone with the process. One that is there is not ours to open or delete.
fn alone_in(folder: &Path) -> Result<File> {
    let lock = folder.join(".legend-dlss-install.lock");
    let mut options = File::options();
    options.write(true).create_new(true);
    #[cfg(windows)]
    {
        use std::os::windows::fs::OpenOptionsExt as _;
        const FILE_FLAG_DELETE_ON_CLOSE: u32 = 0x0400_0000;
        options.share_mode(0).custom_flags(FILE_FLAG_DELETE_ON_CLOSE);
    }
    options.open(&lock).map_err(|e| match e.kind() {
        // It stays behind only where the PC itself went off.
        std::io::ErrorKind::AlreadyExists => {
            anyhow::anyhow!("another Legend is installing there; if none is, delete {}", lock.display())
        }
        _ => anyhow::Error::new(e).context(format!("creating {}", lock.display())),
    })
}

/// Puts `bytes` into `folder` as `library`, if they are exactly that. What stands there is never
/// replaced, nor is any file of the folder but our own written to or removed.
fn store(library: &Library, bytes: &[u8], folder: &Path) -> Result<There> {
    let name = library.name;
    let prove = |bytes: &[u8]| -> Result<()> {
        ensure!(bytes.len() as u64 == library.size, "{name}: {} bytes instead of {}", bytes.len(), library.size);
        verify_sha256(bytes, library.sha256).context(name)
    };
    prove(bytes)?;
    let target = folder.join(name);
    let writing = || format!("writing {}", target.display());
    let (mut file, partial) = new_file(folder, &format!("{name}.legend")).with_context(writing)?;
    let put = || -> Result<There> {
        file.write_all(bytes)?;
        file.sync_all()?;
        drop(file);
        // What is on the disk, not what was meant to be.
        prove(&fs::read(&partial)?)?;
        match rename_new(&partial, &target) {
            Ok(()) => Ok(There::Ours),
            Err(e) => match judge(library, folder)? {
                // One the player put there in the meantime is theirs.
                Some(there) => {
                    fs::remove_file(&partial)?;
                    Ok(there)
                }
                None => Err(e.into()),
            },
        }
    };
    put().inspect_err(|_| _ = fs::remove_file(&partial)).with_context(writing)
}

/// Renames `from` to `to`, unless there is a `to` ([`fs::rename`] would replace it).
#[cfg(windows)]
fn rename_new(from: &Path, to: &Path) -> std::io::Result<()> {
    use std::os::windows::ffi::OsStrExt as _;
    use windows_sys::Win32::Storage::FileSystem::{MOVEFILE_WRITE_THROUGH, MoveFileExW};
    let wide = |path: &Path| path.as_os_str().encode_wide().chain([0]).collect::<Vec<u16>>();
    let (from, to) = (wide(from), wide(to));
    // SAFETY: two paths that end in a zero, alive through the call.
    if unsafe { MoveFileExW(from.as_ptr(), to.as_ptr(), MOVEFILE_WRITE_THROUGH) } == 0 {
        return Err(std::io::Error::last_os_error());
    }
    Ok(())
}

#[cfg(not(windows))]
fn rename_new(from: &Path, to: &Path) -> std::io::Result<()> {
    fs::hard_link(from, to)?;
    fs::remove_file(from)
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

    fn anywhere(_: &Path) -> Result<()> {
        Ok(())
    }

    fn done(installed: &[&'static str]) -> InstallStep {
        InstallStep::Done { installed: installed.into(), kept: Vec::new() }
    }

    /// Why it failed, with nothing installed before that.
    fn why(step: InstallStep) -> String {
        match step {
            InstallStep::Failed { installed, why } if installed.is_empty() => why,
            other => panic!("{other:?}"),
        }
    }

    #[test]
    fn a_file_that_is_not_the_pinned_one_never_gets_into_the_folder() {
        let (dir, work) = (folder("refused"), Work::default());
        for (bytes, reason) in [(&b"hell"[..], "4 bytes instead of 5"), (b"hello!", "6 bytes"), (b"hellO", "SHA-256 mismatch"), (b"", "0 bytes")] {
            let said = why(work.install(&[&GOOD], &dir, anywhere, |_, _| Ok(bytes.to_vec())));
            assert!(said.contains(reason) && said.contains("good.dll"), "{said}");
            assert!(files_in(&dir).is_empty(), "{:?}", files_in(&dir));
        }
        // Offline: the file is named, and nothing is left behind.
        assert_eq!(why(work.install(&[&GOOD], &dir, anywhere, |_, _| anyhow::bail!("err 12007"))), "good.dll: err 12007");
        assert!(files_in(&dir).is_empty());
        fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn proven_files_are_installed_and_the_players_own_is_kept() {
        assert_eq!(sha256_hex(b"hello"), GOOD.sha256);
        // The folder is made, and the files come one after the other.
        let (dir, work) = (folder("installed"), Work::default());
        let mut asked = Vec::new();
        let both = work.install(&[&GOOD, &OTHER], &dir, anywhere, |nth, library| {
            asked.push((nth, library.name));
            Ok(b"hello".to_vec())
        });
        assert_eq!(both, done(&["good.dll", "other.dll"]));
        assert_eq!(asked, [(1, "good.dll"), (2, "other.dll")]);
        assert_eq!(files_in(&dir), ["good.dll", "other.dll"]);
        assert_eq!(fs::read(dir.join("good.dll")).unwrap(), b"hello");
        // Both there and whole: nothing is fetched.
        assert_eq!(work.install(&[&GOOD, &OTHER], &dir, anywhere, |_, _| panic!("a needless download")), done(&["good.dll", "other.dll"]));

        // The second fails: the first stays, whole, and is named; nothing half is there.
        fs::remove_dir_all(&dir).unwrap();
        let second = |nth: usize, _| Ok(if nth == 1 { b"hello".to_vec() } else { b"nope!".to_vec() });
        let InstallStep::Failed { installed, why } = work.install(&[&GOOD, &OTHER], &dir, anywhere, second) else { panic!() };
        assert_eq!(installed, ["good.dll"]);
        assert!(why.contains("other.dll: SHA-256 mismatch"), "{why}");
        assert_eq!(files_in(&dir), ["good.dll"]);

        // What was there before is not replaced and not fetched, and what comes there during the
        // download is not replaced either. Both are named, unless they are the same files.
        fs::write(dir.join("good.dll"), b"mine").unwrap();
        let step = work.install(&[&GOOD, &OTHER], &dir, anywhere, |_, library| {
            assert_eq!(library.name, "other.dll");
            fs::write(dir.join("other.dll"), b"also mine").unwrap();
            Ok(b"hello".to_vec())
        });
        assert_eq!(step, InstallStep::Done { installed: Vec::new(), kept: vec!["good.dll", "other.dll"] });
        assert_eq!(fs::read(dir.join("good.dll")).unwrap(), b"mine");
        assert_eq!(fs::read(dir.join("other.dll")).unwrap(), b"also mine");
        assert_eq!(files_in(&dir), ["good.dll", "other.dll"]);
        fs::remove_file(dir.join("other.dll")).unwrap();
        let step = work.install(&[&OTHER], &dir, anywhere, |_, _| {
            fs::write(dir.join("other.dll"), b"hello").unwrap();
            Ok(b"hello".to_vec())
        });
        assert_eq!(step, done(&["other.dll"]));
        assert_eq!(files_in(&dir), ["good.dll", "other.dll"]);
        fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn nothing_is_created_where_legend_may_not_write() {
        let (dir, work) = (folder("forbidden"), Work::default());
        let no = |_: &Path| anyhow::bail!("the game's folder");
        assert_eq!(why(work.install(&[&GOOD], &dir, no, |_, _| panic!("a download for nothing"))), "the game's folder");
        assert!(!dir.exists(), "not even the folder");

        // Allowed at first and not after the download, as if it had been swapped for a link.
        let asked = std::cell::Cell::new(0);
        let swapped = |_: &Path| {
            asked.set(asked.get() + 1);
            ensure!(asked.get() == 1, "the game's folder");
            Ok(())
        };
        assert_eq!(why(work.install(&[&GOOD], &dir, swapped, |_, _| Ok(b"hello".to_vec()))), "the game's folder");
        assert!(files_in(&dir).is_empty());
        fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn two_launchers_do_not_install_into_one_folder_at_once() {
        let dir = folder("two");
        let (first, second) = (Work::default(), Work::default());
        let step = first.install(&[&GOOD], &dir, anywhere, |_, _| {
            let other = why(second.install(&[&GOOD], &dir, anywhere, |_, _| panic!("a second download")));
            assert!(other.contains("another Legend is installing"), "{other}");
            Ok(b"hello".to_vec())
        });
        assert_eq!(step, done(&["good.dll"]));
        // The lock goes with the first, and the second finds the file whole.
        assert_eq!(files_in(&dir), ["good.dll"]);
        assert_eq!(second.install(&[&GOOD], &dir, anywhere, |_, _| panic!("a needless download")), done(&["good.dll"]));
        fs::remove_dir_all(&dir).unwrap();
    }

    /// Every name of the folder's files and what is in them.
    fn contents(dir: &Path) -> Vec<(String, Vec<u8>)> {
        files_in(dir).into_iter().map(|name| (name.clone(), fs::read(dir.join(&name)).unwrap())).collect()
    }

    /// The names Legend would use for its own files are taken: it takes others, and what is there
    /// stays as it is, also where the install fails. Only a lock that is there stops it.
    #[test]
    fn files_that_are_not_ours_are_never_written_to_or_removed() {
        let (dir, work, id) = (folder("foreign"), Work::default(), std::process::id());
        fs::create_dir_all(&dir).unwrap();
        for nth in 0..2 {
            for stem in [".legend-write-probe", "good.dll.legend"] {
                fs::write(dir.join(format!("{stem}-{id}-{nth}.tmp")), format!("theirs {nth}")).unwrap();
            }
        }
        fs::write(dir.join("good.dll.legend-tmp"), b"cut off").unwrap();
        let before = contents(&dir);
        let refused = why(work.install(&[&GOOD], &dir, anywhere, |_, _| Ok(b"hellO".to_vec())));
        assert!(refused.contains("SHA-256 mismatch"), "{refused}");
        assert_eq!(contents(&dir), before);

        let lock = dir.join(".legend-dlss-install.lock");
        fs::write(&lock, b"theirs").unwrap();
        let locked = why(work.install(&[&GOOD], &dir, anywhere, |_, _| panic!("a download for nothing")));
        assert!(locked.contains("another Legend is installing") && locked.contains(&lock.display().to_string()), "{locked}");
        assert_eq!(fs::read(&lock).unwrap(), b"theirs");
        fs::remove_file(&lock).unwrap();
        assert_eq!(contents(&dir), before);

        assert_eq!(work.install(&[&GOOD], &dir, anywhere, |_, _| Ok(b"hello".to_vec())), done(&["good.dll"]));
        let mut after = contents(&dir);
        after.retain(|(name, _)| name != "good.dll");
        assert_eq!(after, before);
        fs::remove_dir_all(&dir).unwrap();
    }

    /// A folder that takes no new files, from the start or only after the download.
    #[cfg(windows)]
    #[test]
    fn a_folder_that_takes_no_files_is_left_as_it_is() {
        let (dir, work) = (folder("denied"), Work::default());
        fs::create_dir_all(&dir).unwrap();
        fs::write(dir.join("good.dll.legend-tmp"), b"theirs").unwrap();
        let before = contents(&dir);
        let may = |yes: bool| {
            // Everyone: no new files and folders. The owner can take that back.
            let rule: &[&str] = if yes { &["/remove:d", "*S-1-1-0"] } else { &["/deny", "*S-1-1-0:(WD,AD)"] };
            let done = std::process::Command::new("icacls.exe").arg(&dir).args(rule).output().unwrap();
            assert!(done.status.success(), "{}", String::from_utf8_lossy(&done.stderr));
        };
        may(false);
        let said = why(work.install(&[&GOOD], &dir, anywhere, |_, _| panic!("a download for nothing")));
        may(true);
        assert!(said.contains("not writable"), "{said}");
        assert_eq!(contents(&dir), before);
        let said = why(work.install(&[&GOOD], &dir, anywhere, |_, _| {
            may(false);
            Ok(b"hello".to_vec())
        }));
        may(true);
        assert!(said.contains("writing ") && said.contains("good.dll"), "{said}");
        assert_eq!(contents(&dir), before);
        fs::remove_dir_all(&dir).unwrap();
    }

    const CHILD: &str = "LEGEND_TEST_INSTALL";

    /// Run by the test below in a process of its own: an install whose download lasts until it is
    /// told to go on. Does nothing otherwise.
    #[test]
    fn install_child() {
        let Some(dir) = std::env::var_os(CHILD).map(std::path::PathBuf::from) else { return };
        let step = Work::default().install(&[&GOOD], &dir, anywhere, |_, _| {
            fs::write(dir.with_extension("began"), b"").unwrap();
            wait_for(&dir.with_extension("go"));
            Ok(b"hello".to_vec())
        });
        assert_eq!(step, done(&["good.dll"]));
    }

    fn wait_for(path: &Path) {
        let began = std::time::Instant::now();
        while !path.exists() {
            assert!(began.elapsed().as_secs() < 60, "{}", path.display());
            std::thread::sleep(std::time::Duration::from_millis(5));
        }
    }

    /// Two real processes: the second is refused while the first is at it and touches nothing. The
    /// first one's end frees the folder, also where it was killed.
    #[test]
    fn a_second_process_waits_its_turn_and_a_killed_one_leaves_no_lock() {
        let dir = folder("processes");
        let (began, go) = (dir.with_extension("began"), dir.with_extension("go"));
        for killed in [false, true] {
            for old in [&began, &go] {
                let _ = fs::remove_file(old);
            }
            let mut first = std::process::Command::new(std::env::current_exe().unwrap())
                .args(["--exact", "dlss_install::tests::install_child"])
                .env(CHILD, &dir)
                .stdout(std::process::Stdio::null())
                .spawn()
                .unwrap();
            wait_for(&began);
            let during = files_in(&dir);
            assert_eq!(during, [".legend-dlss-install.lock"]);
            let second = why(Work::default().install(&[&GOOD], &dir, anywhere, |_, _| panic!("a second download")));
            assert!(second.contains("another Legend is installing"), "{second}");
            assert_eq!(files_in(&dir), during);
            if killed {
                first.kill().unwrap();
                first.wait().unwrap();
                assert!(files_in(&dir).is_empty());
                let next = Work::default().install(&[&GOOD], &dir, anywhere, |_, _| Ok(b"hello".to_vec()));
                assert_eq!(next, done(&["good.dll"]));
            } else {
                fs::write(&go, b"").unwrap();
                assert!(first.wait().unwrap().success());
            }
            assert_eq!(contents(&dir), [("good.dll".to_owned(), b"hello".to_vec())]);
            fs::remove_dir_all(&dir).unwrap();
        }
        for old in [&began, &go] {
            let _ = fs::remove_file(old);
        }
    }

    #[test]
    fn nothing_is_put_into_the_folder_after_the_launcher_was_closed() {
        let (dir, work) = (folder("closed"), Work::default());
        let step = work.install(&[&GOOD, &OTHER], &dir, anywhere, |nth, _| {
            if nth == 2 {
                work.close();
            }
            Ok(b"hello".to_vec())
        });
        assert_eq!(step, InstallStep::Failed { installed: vec!["good.dll"], why: "the launcher was closed".to_owned() });
        assert_eq!(files_in(&dir), ["good.dll"]);
        fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn the_end_of_a_download_is_said_once_and_not_forgotten_before() {
        let work = Work::default();
        assert!(!work.running() && work.news().is_none());
        assert!(work.begin(&GOOD, 2) && work.running());
        assert!(!work.begin(&GOOD, 2), "one at a time");
        work.bytes.store(5, Ordering::Relaxed);
        work.fetching(2, 2, &OTHER);
        assert_eq!(work.bytes.load(Ordering::Relaxed), 0);
        // Opening the popup in the middle of it changes nothing.
        work.forget();
        assert_eq!(work.step(), InstallStep::Fetching { nth: 2, of: 2, library: &OTHER });
        assert!(work.news().is_none());

        let failed = InstallStep::Failed { installed: vec!["good.dll"], why: "offline".to_owned() };
        work.run(|| failed.clone());
        // Nor between its end and the picture that says it.
        work.forget();
        assert_eq!(work.news(), Some(failed.clone()));
        assert_eq!((work.news(), work.step()), (None, failed));
        work.forget();
        assert_eq!(work.step(), InstallStep::Idle);

        // A thread that dies does not leave a download behind that never ends.
        assert!(work.begin(&GOOD, 1));
        work.run(|| panic!("a bug"));
        assert!(!work.running() && matches!(work.news(), Some(InstallStep::Failed { .. })));
        assert!(work.begin(&GOOD, 1), "and it can be tried again");
    }

    /// The real files over the real way, into a folder of its own (about 115 MB): by hand.
    #[test]
    #[ignore = "downloads from NVIDIA's GitHub repository"]
    fn nvidias_files_come_as_pinned() {
        let dir = folder("real");
        let get = |_, library: &'static Library| crate::updater::download_from_github(&library.url(), Default::default());
        assert_eq!(Work::default().install(&ALL, &dir, anywhere, get), done(&ALL.map(|library| library.name)));
        assert_eq!(files_in(&dir), ["nvngx_dlss.dll", "nvngx_dlssd.dll", "nvngx_dlssg.dll"]);
        fs::remove_dir_all(&dir).unwrap();
    }
}
