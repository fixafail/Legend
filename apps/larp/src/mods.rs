//! Native mod DLL/ASI loader and MFG Unlocker loader for `larp`.
//!
//! - `LARP_MFG_UNLOCKER=1` (or `true`/`on`) or `LARP_MFG_UNLOCKER_DLL=<path>`: enables the
//!   built-in native MFG unlocker (`2x`–`6x` on RTX 40 Ada / RTX 50 Blackwell) and also loads
//!   an external MFG Unlocker DLL (`winmm.dll` or `MFGUnlocker.dll`) before the D3D12 device or
//!   Streamline initializes when present (picking Streamline automatically if external proxy +
//!   Streamline files exist on RTX 30/20-series GPUs via `fg_choice`).
//! - Built-in `mods\` loader: loads every `.dll` / `.asi` in `<larp-root>\mods`, `<exe-dir>\mods`,
//!   and `%LOCALAPPDATA%\larp\mods` (deduplicated by filename). Set `LARP_NO_MODS=1` to disable.
//!   The `.asi` files beside `ViceHook.dll` are left to ViceHook, which loads them itself,
//!   once it has loaded; if it fails to load, larp loads them as without it.
//! - A `winmm.dll` proxy beside `larp.exe`: `winmm.dll` is delay-loaded (`build.rs`), so it is
//!   loaded here, first, by its full path, instead of while Windows starts the process (the
//!   log and the run summary say which `winmm.dll` was loaded and from where).
//! - `LARP_HOST_NAME=<file name>` (`host_name`): the main module goes by that name while all of
//!   the above load, for mods that only start in a host program they know.

use std::collections::HashSet;
use std::path::{Path, PathBuf};
use std::sync::OnceLock;

/// Non-system `winmm.dll` proxy loaded beside `larp.exe` by [`load_winmm`].
static WINMM_PROXY: OnceLock<PathBuf> = OnceLock::new();

/// Windows found no file for the DLL or for one it needs.
#[cfg(windows)]
const ERROR_MOD_NOT_FOUND: u32 = 126;
/// The path given is not a valid one.
#[cfg(windows)]
const ERROR_BAD_PATHNAME: u32 = 161;

/// Loads a mod's DLL. What it needs is looked for in its own folder first: a mod brings its
/// libraries along, and the plain search never looks there. A DLL that does not load so for want
/// of a file gets the plain search, which looks in the current folder and on `PATH` too.
#[cfg(windows)]
fn load_library(path: &Path) -> Result<(), u32> {
    load_with(path, load_flagged)
}

#[cfg(windows)]
fn load_with(path: &Path, mut load: impl FnMut(&Path, u32) -> Result<(), u32>) -> Result<(), u32> {
    use windows_sys::Win32::System::LibraryLoader::{LOAD_LIBRARY_SEARCH_DEFAULT_DIRS, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR};

    // Windows takes the DLL's own folder only from a full path. One that cannot be made is not
    // loaded: under the plain search the bare name could load another file of that name.
    let path = match std::path::absolute(path) {
        Ok(path) => path,
        Err(e) => {
            tracing::warn!(path = %path.display(), error = %e, "no full path for the DLL; not loaded");
            return Err(e.raw_os_error().map_or(ERROR_BAD_PATHNAME, |code| code as u32));
        }
    };
    match load(&path, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS) {
        Err(ERROR_MOD_NOT_FOUND) => {
            let done = load(&path, 0);
            if done.is_ok() {
                tracing::info!(
                    path = %path.display(),
                    "loaded by the plain search (current folder and PATH included): what it needs is not beside it"
                );
            }
            done
        }
        done => {
            if done.is_ok() {
                tracing::debug!(path = %path.display(), "loaded with its own folder searched first");
            }
            done
        }
    }
}

/// `LoadLibraryExW`; with no `flags` it is `LoadLibraryW`.
#[cfg(windows)]
fn load_flagged(path: &Path, flags: u32) -> Result<(), u32> {
    use std::os::windows::ffi::OsStrExt;
    use windows_sys::Win32::Foundation::GetLastError;
    use windows_sys::Win32::System::LibraryLoader::LoadLibraryExW;

    let wide: Vec<u16> = path.as_os_str().encode_wide().chain(std::iter::once(0)).collect();
    // SAFETY: NUL-terminated UTF-16 path.
    let handle = unsafe { LoadLibraryExW(wide.as_ptr(), std::ptr::null_mut(), flags) };
    if handle.is_null() {
        // SAFETY: the calling thread's own error.
        Err(unsafe { GetLastError() })
    } else {
        Ok(())
    }
}

#[cfg(not(windows))]
fn load_library(_path: &Path) -> Result<(), u32> {
    Err(0)
}

/// Whether an external MFG Unlocker DLL was loaded.
#[allow(dead_code)]
pub fn mfg_loaded() -> bool {
    larp_hle::mfg::external_loaded()
}

/// Whether MFG Unlocker is asked for: `LARP_MFG_UNLOCKER=1`/`true`/`on` (the
/// environment's, or the settings menu's start option) or
/// `LARP_MFG_UNLOCKER_DLL`.
fn mfg_asked() -> bool {
    larp_core::config::env_path("LARP_MFG_UNLOCKER_DLL").is_some() || larp_hle::mfg::enabled()
}

/// Where an external MFG Unlocker DLL (`winmm.dll` or `MFGUnlocker.dll`) is
/// looked for, in order: `LARP_MFG_UNLOCKER_DLL` alone when set, else the
/// `mfg` folders, falling back to a `winmm.dll` proxy beside `larp.exe`.
fn mfg_candidates() -> Vec<PathBuf> {
    if let Some(explicit) = larp_core::config::env_path("LARP_MFG_UNLOCKER_DLL") {
        return vec![explicit];
    }
    let mut dirs = Vec::new();
    let mut bin_winmm = None;
    if let Ok(exe) = std::env::current_exe() {
        if let Some(bin_dir) = exe.parent() {
            dirs.push(bin_dir.join("mfg"));
            if let Some(root) = bin_dir.parent() {
                dirs.push(root.join("mfg"));
            }
            bin_winmm = Some(bin_dir.join("winmm.dll"));
        }
    }
    if let Some(local) = std::env::var_os("LOCALAPPDATA").map(PathBuf::from) {
        dirs.push(local.join("larp").join("mfg"));
        dirs.push(local.join("larp").join("mfg-unlocker"));
        dirs.push(local.join("darner").join("mfg"));
        // Darner's packaged layout uses `mfg-unlocker\` (not only `mfg\`).
        dirs.push(local.join("darner").join("mfg-unlocker"));
    }
    let mut candidates: Vec<PathBuf> = dirs
        .into_iter()
        .flat_map(|dir| [dir.join("winmm.dll"), dir.join("MFGUnlocker.dll")])
        .collect();
    if let Some(beside) = bin_winmm {
        candidates.push(beside);
    }
    candidates
}

/// What MFG Unlocker needs that is not there.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Missing {
    /// Streamline's files (`larp_hle::slfg::find_runtime`).
    Streamline,
    /// The unlocker's own `winmm.dll`.
    Proxy,
    Both,
}

/// What is done about the frame generation backend at the start.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
struct FgChoice {
    /// The Streamline backend is picked for the unlocker
    /// (`larp_hle::slfg::prefer`); else the backend is as without it.
    streamline: bool,
    /// What the one warning is of, if there is one.
    warn: Option<Missing>,
}

/// The frame generation backend with MFG Unlocker. The unlocker lets DLSS
/// frame generation through only once Streamline has started; on larp's own
/// NGX path it refuses every creation (`0xBAD00001`). So with the unlocker
/// asked for (`unlocker`), no backend named by the user (`backend_named`:
/// `LARP_FG_BACKEND` is set), Streamline's files found (`streamline`) and
/// the unlocker's `winmm.dll` found (`proxy`), Streamline is picked. A
/// backend the user named stands; without the unlocker nothing is done.
/// Whatever is missing is warned of once and the backend left as it was.
fn fg_choice(unlocker: bool, backend_named: bool, streamline: bool, proxy: bool) -> FgChoice {
    let leave = |warn| FgChoice { streamline: false, warn };
    if !unlocker {
        return leave(None);
    }
    if backend_named {
        // Streamline's own start says what it misses.
        return leave((!proxy).then_some(Missing::Proxy));
    }
    match (streamline, proxy) {
        (true, true) => FgChoice { streamline: true, warn: None },
        (false, true) => leave(Some(Missing::Streamline)),
        (true, false) => leave(Some(Missing::Proxy)),
        (false, false) => leave(Some(Missing::Both)),
    }
}

fn folders(paths: &[PathBuf]) -> String {
    let shown: Vec<String> = paths.iter().map(|p| p.display().to_string()).collect();
    if shown.is_empty() { "no folder".to_owned() } else { shown.join(", ") }
}

/// The one warning of [`fg_choice`]: each file missing, where it was looked
/// for and what follows, then what to do on a line of its own. `streamline` is what
/// `larp_hle::slfg::find_runtime` missed, `proxy` every path tried for the
/// unlocker's `winmm.dll`.
fn fg_warning(missing: Missing, streamline: Option<&larp_hle::slfg::MissingFile>, proxy: &[PathBuf]) -> String {
    let mut lines = Vec::new();
    if matches!(missing, Missing::Proxy | Missing::Both) {
        lines.push(format!(
            "MFG Unlocker: its winmm.dll was not found (looked for: {}), so it is not loaded",
            folders(proxy)
        ));
        lines.push("put it in the mfg folder beside larp.exe, or set LARP_MFG_UNLOCKER_DLL to the file".to_owned());
    }
    if matches!(missing, Missing::Streamline | Missing::Both) {
        let nowhere: &[PathBuf] = &[];
        let (file, searched) = streamline.map_or(("sl.interposer.dll", nowhere), |m| (m.file, m.searched.as_slice()));
        lines.push(format!(
            "MFG Unlocker: Streamline's {file} was not found (looked in: {}), so frame generation stays on the ngx \
             backend, where the unlocker refuses DLSS frame generation",
            folders(searched)
        ));
        lines.push(
            "put sl.interposer.dll, sl.common.dll, sl.dlss_g.dll, sl.reflex.dll and sl.pcl.dll in the streamline \
             folder beside larp.exe, or set LARP_STREAMLINE_DIR to their folder"
                .to_owned(),
        );
    }
    lines.join("\n  ")
}

fn should_use_builtin_unlocker(has_dll: bool, explicit_dll: bool, arch: larp_hle::mfg::Arch) -> bool {
    !has_dll && !explicit_dll && arch != larp_hle::mfg::Arch::AmpereTuring
}

/// Loads MFG Unlocker before D3D12 / Streamline initialization when
/// requested, and picks the frame generation backend it works with
/// ([`fg_choice`]).
pub fn load_mfg() {
    if !mfg_asked() {
        return;
    }
    let explicit_dll = larp_core::config::env_path("LARP_MFG_UNLOCKER_DLL").is_some();
    let searched = mfg_candidates();
    let dll = searched.iter().find(|p| p.is_file()).cloned();
    let beside_proxy = (!explicit_dll).then(|| WINMM_PROXY.get().cloned()).flatten();
    let arch = larp_hle::mfg::arch();
    if should_use_builtin_unlocker(dll.is_some() || beside_proxy.is_some(), explicit_dll, arch) {
        tracing::info!(
            ?arch,
            "LARP_MFG_UNLOCKER=1: built-in native MFG unlocker active (no external mfg\\winmm.dll needed on RTX 40/50)"
        );
        return;
    }
    let backend_named = std::env::var_os("LARP_FG_BACKEND").is_some_and(|v| !v.to_string_lossy().trim().is_empty());
    let streamline = larp_hle::slfg::find_runtime();
    let has_proxy = dll.is_some() || beside_proxy.is_some();
    let choice = fg_choice(true, backend_named, streamline.is_ok(), has_proxy);
    if let Some(missing) = choice.warn {
        tracing::warn!("{}", fg_warning(missing, streamline.as_ref().err(), &searched));
    }
    let already_loaded_beside = beside_proxy.as_ref().is_some_and(|proxy| {
        dll.as_ref().is_none_or(|d| {
            d.to_string_lossy()
                .eq_ignore_ascii_case(&proxy.to_string_lossy())
        })
    });
    if already_loaded_beside
        && let Some(proxy) = beside_proxy
    {
        larp_hle::mfg::set_external_loaded(true);
        if choice.streamline
            && let Ok(dir) = &streamline
        {
            larp_hle::slfg::prefer();
            tracing::info!(
                streamline = %dir.display(),
                "frame generation: Streamline backend picked for MFG Unlocker (LARP_FG_BACKEND is not set)"
            );
        }
        tracing::info!(
            path = %proxy.display(),
            "MFG Unlocker active via winmm.dll proxy already loaded beside larp.exe (Backspace opens its menu)"
        );
        eprintln!("MFG Unlocker active ({}). Backspace opens its menu.", proxy.display());
        warn_ampere_external_unlocker_dlss();
        return;
    }
    let Some(dll) = dll else { return };
    if streamline.is_err() && !backend_named {
        tracing::warn!(
            path = %dll.display(),
            "MFG Unlocker DLL not loaded because Streamline runtime is missing (avoids 0xBAD00001 on NGX)"
        );
        return;
    }
    match load_library(&dll) {
        Ok(()) => {
            larp_hle::mfg::set_external_loaded(true);
            if choice.streamline
                && let Ok(dir) = &streamline
            {
                larp_hle::slfg::prefer();
                tracing::info!(
                    streamline = %dir.display(),
                    "frame generation: Streamline backend picked for MFG Unlocker (LARP_FG_BACKEND is not set)"
                );
            }
            tracing::info!(path = %dll.display(), "MFG Unlocker loaded (Backspace opens its menu)");
            eprintln!("MFG Unlocker loaded ({}). Backspace opens its menu.", dll.display());
            warn_ampere_external_unlocker_dlss();
        }
        Err(code) => {
            tracing::warn!(path = %dll.display(), error = code, "MFG Unlocker failed to load");
            eprintln!("MFG Unlocker did not load (Windows error {code}): running without it.");
        }
    }
}

/// External MFG Unlocker detours NGX; on Ampere/Turing that often breaks larp's
/// direct DLSS SuperSampling init (`0xBAD00004`) while Streamline FG still works
/// (#818, #1080). Ada/Blackwell use the built-in unlocker path above and skip this.
fn warn_ampere_external_unlocker_dlss() {
    if !matches!(larp_hle::mfg::arch(), larp_hle::mfg::Arch::AmpereTuring) {
        return;
    }
    tracing::warn!(
        "MFG Unlocker (external): on RTX 20/30 the unlocker's NGX detours often make larp's DLSS \
         upscaler fail with 0xBAD00004; Streamline frame generation still works. For DLSS \
         SuperSampling without that error, unset LARP_MFG_UNLOCKER or remove the unlocker DLL \
         (see #818 / #1080)."
    );
}

/// Plugin hosts that load every `.asi` in their own folder themselves (lowercase
/// file names). ViceHook's `loadPlugins` loads each `*.asi` beside `ViceHook.dll`
/// from a copy in `%TEMP%`, so that Insert can reload them.
const ASI_HOSTS: &[&str] = &["vicehook.dll"];

/// What happened to one mod file in [`load_folders`].
#[derive(Debug, PartialEq, Eq)]
enum ModEvent {
    /// larp loaded it.
    Loaded(PathBuf),
    /// larp's [`load_library`] failed with this Windows error.
    Failed(PathBuf, u32),
    /// An `.asi` beside a plugin host ([`ASI_HOSTS`]) that larp loaded: the
    /// host loads it. Loaded by larp as well, it would run twice (once from the
    /// mods folder, once from the host's copy), or fail with error 126 when it
    /// sorts before the host DLL it imports.
    LeftToHost { asi: PathBuf, host: PathBuf },
}

fn has_ext(path: &Path, ext: &str) -> bool {
    path.extension().is_some_and(|e| e.eq_ignore_ascii_case(ext))
}

fn file_stem(path: &Path) -> String {
    path.file_stem().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default()
}

/// Loads the mods of `folders` (each one's `.dll` and `.asi` files, the
/// folders in search order) with `load`, by file name within a folder, a file
/// name already seen in an earlier folder skipped, and tells `event` what
/// happened to each. In a folder with a plugin host larp loads (one that is
/// not a duplicate of a host in an earlier folder), the `.asi` files wait for
/// the host's result: left to the host once it has loaded, else loaded by
/// larp after it, as without a host.
fn load_folders(
    folders: Vec<Vec<PathBuf>>,
    mut load: impl FnMut(&Path) -> Result<(), u32>,
    mut event: impl FnMut(ModEvent),
) {
    let lower = |p: &Path| p.file_name().map(|n| n.to_string_lossy().to_ascii_lowercase());
    let mut seen: HashSet<String> = HashSet::new();
    let mut load_one = |path: PathBuf, event: &mut dyn FnMut(ModEvent)| -> bool {
        match load(&path) {
            Ok(()) => {
                event(ModEvent::Loaded(path));
                true
            }
            Err(code) => {
                event(ModEvent::Failed(path, code));
                false
            }
        }
    };
    for mut files in folders {
        files.sort();
        let host = files
            .iter()
            .find(|p| lower(p).is_some_and(|n| ASI_HOSTS.contains(&n.as_str()) && !seen.contains(&n)))
            .cloned();
        let mut waiting: Vec<PathBuf> = Vec::new();
        let mut host_loaded = false;
        for path in files {
            let Some(name) = lower(&path) else { continue };
            if !seen.insert(name) {
                continue;
            }
            if host.is_some() && has_ext(&path, "asi") {
                waiting.push(path);
            } else if host.as_ref() == Some(&path) {
                host_loaded = load_one(path, &mut event);
            } else {
                load_one(path, &mut event);
            }
        }
        for asi in waiting {
            match &host {
                Some(host) if host_loaded => event(ModEvent::LeftToHost { asi, host: host.clone() }),
                _ => {
                    load_one(asi, &mut event);
                }
            }
        }
    }
}

/// Loads `.dll` and `.asi` mods from `<larp-root>\mods`, `<exe-dir>\mods`, and
/// `%LOCALAPPDATA%\larp\mods` ([`load_folders`]).
pub fn load_mods() {
    if std::env::var("LARP_NO_MODS").is_ok_and(|v| v.trim() == "1") {
        return;
    }
    let mut dirs = Vec::new();
    if let Ok(exe) = std::env::current_exe() {
        if let Some(bin_dir) = exe.parent() {
            if let Some(root) = bin_dir.parent() {
                dirs.push(root.join("mods"));
            }
            dirs.push(bin_dir.join("mods"));
        }
    }
    if let Some(local) = std::env::var_os("LOCALAPPDATA").map(PathBuf::from) {
        dirs.push(local.join("larp").join("mods"));
    }

    let folders: Vec<Vec<PathBuf>> = dirs
        .iter()
        .filter_map(|dir| std::fs::read_dir(dir).ok())
        .map(|entries| {
            entries
                .flatten()
                .map(|e| e.path())
                .filter(|p| p.is_file() && (has_ext(p, "dll") || has_ext(p, "asi")))
                .collect()
        })
        .collect();

    load_folders(folders, load_library, |event| match event {
        ModEvent::Loaded(dll) => {
            let name = file_stem(&dll);
            tracing::info!(mod_name = %name, path = %dll.display(), "mod loaded");
            eprintln!("Mod {name} loaded ({}).", dll.display());
        }
        ModEvent::Failed(dll, code) => {
            let name = file_stem(&dll);
            tracing::warn!(mod_name = %name, path = %dll.display(), error = code, "mod failed to load");
            eprintln!("Mod {name} did not load (Windows error {code}): running without it.");
        }
        ModEvent::LeftToHost { asi, host } => {
            let name = file_stem(&asi);
            let host_file = host.file_name().unwrap_or_default().to_string_lossy();
            tracing::info!(
                mod_name = %name,
                path = %asi.display(),
                host = %host.display(),
                "mod left to its plugin host"
            );
            eprintln!("Mod {name}: left to {host_file}, which loads the .asi files beside it.");
        }
    });
}

/// Loads MFG Unlocker, `winmm.dll` (a proxy beside `larp.exe`, else Windows'
/// own), and `mods\`, in that order. `host` (from `host_name::apply`,
/// called before anything else that can load a mod) is dropped, and the main
/// module's real name back, when they are loaded.
pub fn load_all(host: crate::host_name::Guard) {
    load_mfg();
    load_winmm(host.shown_as());
    load_mods();
    drop(host);
}

/// Loads (or finds) `winmm.dll` and says which one it is: the proxy beside
/// `larp.exe`, loaded by its full path, or Windows' own. Skips loading if
/// an external MFG Unlocker already loaded.
#[cfg(windows)]
fn load_winmm(host_name: Option<&str>) {
    use std::os::windows::ffi::OsStrExt;
    use windows_sys::Win32::System::LibraryLoader::{GetModuleFileNameW, GetModuleHandleW, LoadLibraryW};

    if larp_hle::mfg::external_loaded() {
        let name: Vec<u16> = "winmm.dll\0".encode_utf16().collect();
        // SAFETY: NUL-terminated name.
        let module = unsafe { GetModuleHandleW(name.as_ptr()) };
        if !module.is_null() {
            let mut path = [0u16; 520];
            // SAFETY: our own buffer and its length.
            let n = unsafe { GetModuleFileNameW(module, path.as_mut_ptr(), path.len() as u32) };
            let path = String::from_utf16_lossy(&path[..n as usize]);
            let host = host_name.map_or("real name".to_owned(), |n| format!("shown as {n}"));
            tracing::info!(path = %path, host = %host, "winmm.dll already loaded by MFG Unlocker");
            println!("mods           winmm.dll: {path} (MFG Unlocker, already loaded); program {host} while it loaded");
        } else {
            tracing::debug!("mods: skipping load_winmm (external MFG Unlocker already active)");
        }
        return;
    }

    fn wide(s: &std::ffi::OsStr) -> Vec<u16> {
        s.encode_wide().chain(Some(0)).collect()
    }
    let beside = std::env::current_exe()
        .ok()
        .and_then(|exe| exe.parent().map(|d| d.join("winmm.dll")))
        .filter(|p| p.is_file());
    let system = system_directory();
    let name = wide("winmm.dll".as_ref());
    // SAFETY: NUL-terminated name.
    let mut module = unsafe { GetModuleHandleW(name.as_ptr()) };
    let already = !module.is_null();
    if module.is_null() {
        // Windows' own by its full path too: by its bare name the search could find another first.
        let Some(target) = beside.clone().or_else(|| system.as_ref().map(|dir| dir.join("winmm.dll"))) else {
            tracing::warn!("winmm.dll not loaded: Windows' system folder is not known");
            eprintln!("mods: winmm.dll did not load.");
            return;
        };
        let target = wide(target.as_os_str());
        // SAFETY: NUL-terminated path.
        module = unsafe { LoadLibraryW(target.as_ptr()) };
    }
    if module.is_null() {
        // SAFETY: the calling thread's own error.
        let code = unsafe { windows_sys::Win32::Foundation::GetLastError() };
        tracing::warn!(error = code, "winmm.dll did not load");
        eprintln!("mods: winmm.dll did not load.");
        return;
    }
    let mut path = [0u16; 520];
    // SAFETY: our own buffer and its length.
    let n = unsafe { GetModuleFileNameW(module, path.as_mut_ptr(), path.len() as u32) };
    let path = String::from_utf16_lossy(&path[..n as usize]);
    // (A system folder not known is taken for one, as before.)
    let is_system = system.is_none_or(|dir| {
        let dir = dir.to_string_lossy().to_ascii_lowercase();
        path.to_ascii_lowercase().starts_with(&dir)
    });
    if !is_system {
        let _ = WINMM_PROXY.set(PathBuf::from(&path));
    }
    let kind = if is_system { "Windows' own" } else { "proxy beside larp" };
    let when = if already { "already loaded at startup" } else { "loaded now" };
    let host = host_name.map_or("real name".to_owned(), |n| format!("shown as {n}"));
    tracing::info!(path = %path, kind, when, host = %host, "winmm.dll");
    println!("mods           winmm.dll: {path} ({kind}, {when}); program {host} while it loaded");
    if !is_system && !mfg_asked() {
        tracing::info!(
            "if this winmm.dll is MFG Unlocker, enable F10 -> Start -> MFG Unlocker (or LARP_MFG_UNLOCKER=1) and place Streamline DLLs in bin\\streamline\\"
        );
    }
    if is_system && beside.is_some() {
        tracing::warn!("a winmm.dll beside larp.exe exists, but Windows' own is the one loaded");
        println!("mods           winmm.dll beside larp.exe NOT in use: Windows' own was loaded first");
    }
}

#[cfg(not(windows))]
fn load_winmm(_host_name: Option<&str>) {}

/// Windows' system folder (`System32`).
#[cfg(windows)]
fn system_directory() -> Option<PathBuf> {
    use std::os::windows::ffi::OsStringExt;
    use windows_sys::Win32::System::SystemInformation::GetSystemDirectoryW;

    let mut buffer = vec![0u16; 260];
    loop {
        // SAFETY: our own buffer and its length.
        let n = unsafe { GetSystemDirectoryW(buffer.as_mut_ptr(), buffer.len() as u32) } as usize;
        if n == 0 {
            return None;
        }
        // Too small: `n` is the length needed, with its terminating zero.
        if n >= buffer.len() {
            buffer.resize(n, 0);
            continue;
        }
        return Some(PathBuf::from(std::ffi::OsString::from_wide(&buffer[..n])));
    }
}

#[cfg(all(test, windows))]
mod load_library_tests {
    use super::{ERROR_MOD_NOT_FOUND, load_flagged, load_library, load_with, system_directory};
    use std::path::{Path, PathBuf};

    /// A DLL of one section and no code that exports `it` and, if `needs` is given, imports `it`
    /// from that DLL.
    fn dll(needs: Option<&str>) -> Vec<u8> {
        const SECTION: usize = 0x200;
        let mut b = vec![0u8; SECTION + 0x200];
        let mut put = |at: usize, bytes: &[u8]| b[at..at + bytes.len()].copy_from_slice(bytes);
        put(0, b"MZ");
        put(0x3C, &0x40u32.to_le_bytes());
        put(0x40, b"PE\0\0");
        put(0x44, &0x8664u16.to_le_bytes()); // x64
        put(0x46, &1u16.to_le_bytes()); // sections
        put(0x54, &240u16.to_le_bytes()); // the optional header's size
        put(0x56, &0x2022u16.to_le_bytes()); // executable, large addresses, a DLL
        const OPTIONAL: usize = 0x58;
        put(OPTIONAL, &0x20Bu16.to_le_bytes());
        put(OPTIONAL + 24, &0x1_8000_0000u64.to_le_bytes()); // image base
        put(OPTIONAL + 32, &0x1000u32.to_le_bytes()); // alignment in memory
        put(OPTIONAL + 36, &0x200u32.to_le_bytes()); // and in the file
        put(OPTIONAL + 40, &6u16.to_le_bytes()); // the system's version
        put(OPTIONAL + 48, &6u16.to_le_bytes()); // the subsystem's
        put(OPTIONAL + 56, &0x2000u32.to_le_bytes()); // the image's size
        put(OPTIONAL + 60, &(SECTION as u32).to_le_bytes()); // the headers'
        put(OPTIONAL + 68, &2u16.to_le_bytes()); // windows
        put(OPTIONAL + 70, &0x160u16.to_le_bytes()); // any address, no execution of data
        put(OPTIONAL + 108, &16u32.to_le_bytes()); // directories
        const HEADER: usize = OPTIONAL + 240;
        put(HEADER, b".rdata");
        put(HEADER + 8, &0x200u32.to_le_bytes());
        put(HEADER + 12, &0x1000u32.to_le_bytes());
        put(HEADER + 16, &0x200u32.to_le_bytes());
        put(HEADER + 20, &(SECTION as u32).to_le_bytes());
        put(HEADER + 36, &0xC000_0040u32.to_le_bytes()); // data, read and written
        // The section's parts: at 0 the exports, at 0x80 the imports, at 0x100 the names.
        let mut words = |at: usize, words: &[u32]| {
            for (i, w) in words.iter().enumerate() {
                put(SECTION + at + i * 4, &w.to_le_bytes());
            }
        };
        words(0, &[0, 0, 0, 0x1102, 1, 1, 1, 0x1028, 0x102C, 0x1030, 0x1102, 0x1102, 0]);
        if needs.is_some() {
            words(0x80, &[0x10C0, 0, 0, 0x1140, 0x10D0]);
            words(0xC0, &[0x1100, 0, 0, 0, 0x1100]);
        }
        put(SECTION + 0x102, b"it\0"); // (after the hint of an import, two zeros)
        put(OPTIONAL + 112, &0x1000u32.to_le_bytes()); // exports
        put(OPTIONAL + 116, &0x80u32.to_le_bytes());
        if let Some(name) = needs {
            assert!(name.len() < 0x80);
            put(SECTION + 0x140, name.as_bytes());
            put(OPTIONAL + 120, &0x1080u32.to_le_bytes()); // imports
            put(OPTIONAL + 124, &40u32.to_le_bytes());
        }
        b
    }

    /// A folder with a mod DLL that needs a DLL of its own; `with` whether that is beside it.
    fn mod_folder(tag: &str, with: bool) -> (PathBuf, PathBuf) {
        let id = format!("{tag}-{}", std::process::id());
        let dir = std::env::temp_dir().join(format!("larp-mod-{id}"));
        std::fs::create_dir_all(&dir).unwrap();
        let library = format!("larp-library-{id}.dll");
        let path = dir.join(format!("larp-mod-{id}.dll"));
        std::fs::write(&path, dll(Some(&library))).unwrap();
        if with {
            std::fs::write(dir.join(library), dll(None)).unwrap();
        }
        (dir, path)
    }

    fn unload(path: &Path) {
        use std::os::windows::ffi::OsStrExt;
        use windows_sys::Win32::Foundation::FreeLibrary;
        use windows_sys::Win32::System::LibraryLoader::GetModuleHandleW;
        let wide: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
        // SAFETY: a terminated path; the module this test loaded, which has no code.
        unsafe {
            let module = GetModuleHandleW(wide.as_ptr());
            assert!(!module.is_null(), "not loaded: {}", path.display());
            FreeLibrary(module);
        }
    }

    #[test]
    fn a_mod_finds_the_library_beside_it() {
        let (dir, path) = mod_folder("beside", true);
        // What went wrong: the plain search does not look in the mod's folder.
        assert_eq!(load_flagged(&path, 0), Err(ERROR_MOD_NOT_FOUND));
        assert_eq!(load_library(&path), Ok(()));
        unload(&path);
        std::fs::remove_dir_all(&dir).unwrap();
    }

    #[test]
    fn a_library_that_is_nowhere_is_still_said() {
        let (dir, path) = mod_folder("missing", false);
        assert_eq!(load_library(&path), Err(ERROR_MOD_NOT_FOUND));
        std::fs::remove_dir_all(&dir).unwrap();
        // A path that is not a full one is made one: Windows refuses it with these flags (87).
        assert_eq!(load_library(Path::new("larp-no-such-mod.dll")), Err(ERROR_MOD_NOT_FOUND));
    }

    #[test]
    fn the_plain_search_comes_second_and_only_for_a_missing_file() {
        for (first, searches) in [(Ok(()), 1), (Err(ERROR_MOD_NOT_FOUND), 2), (Err(193), 1), (Err(1114), 1)] {
            let mut flags = Vec::new();
            let done = load_with(Path::new("a.dll"), |path, f| {
                assert!(path.is_absolute());
                flags.push(f);
                if flags.len() == 1 { first } else { Ok(()) }
            });
            assert_eq!(flags.len(), searches, "{first:?}");
            assert_ne!(flags[0], 0);
            assert!(flags[1..].iter().all(|&f| f == 0));
            assert_eq!(done, if searches == 2 { Ok(()) } else { first });
        }
    }

    /// A path that cannot be made a full one is an error, and nothing is loaded by a bare name.
    #[test]
    fn a_path_that_cannot_be_made_full_is_not_loaded() {
        let done = load_with(Path::new(""), |path, _| panic!("asked to load {}", path.display()));
        assert!(done.is_err_and(|code| code != 0), "{done:?}");
    }

    #[test]
    fn windows_own_winmm_is_found_by_its_full_path() {
        let dir = system_directory().unwrap();
        assert!(dir.is_absolute() && dir.join("winmm.dll").is_file(), "{}", dir.display());
    }
}

#[cfg(test)]
mod load_folders_tests {
    use super::*;

    fn folder(dir: &str, files: &[&str]) -> Vec<PathBuf> {
        files.iter().map(|f| Path::new(dir).join(f)).collect()
    }

    /// Runs [`load_folders`] with a stand-in loader that fails with error 126
    /// for the file names in `failing`: the paths it was asked to load, in
    /// order, and the events.
    fn run(folders: Vec<Vec<PathBuf>>, failing: &[&str]) -> (Vec<PathBuf>, Vec<ModEvent>) {
        let mut asked = Vec::new();
        let mut events = Vec::new();
        load_folders(
            folders,
            |path| {
                asked.push(path.to_path_buf());
                let name = path.file_name().unwrap_or_default().to_string_lossy();
                if failing.iter().any(|f| f.eq_ignore_ascii_case(&name)) { Err(126) } else { Ok(()) }
            },
            |event| events.push(event),
        );
        (asked, events)
    }

    fn loaded(path: &str) -> ModEvent {
        ModEvent::Loaded(PathBuf::from(path))
    }

    fn left(asi: &str, host: &str) -> ModEvent {
        ModEvent::LeftToHost { asi: PathBuf::from(asi), host: PathBuf::from(host) }
    }

    fn paths(list: &[&str]) -> Vec<PathBuf> {
        list.iter().map(PathBuf::from).collect()
    }

    #[test]
    fn asi_beside_a_loaded_vicehook_are_left_to_it_whatever_their_name_sorts_as() {
        // Kerosene.asi sorts before ViceHook.dll (it failed with 126); ViceMenu.asi,
        // which ships with ViceHook, sorts after it (it was loaded twice).
        let mods = folder(r"C:\Larp\mods", &["ViceMenu.asi", "ViceHook.dll", "Kerosene.asi"]);
        let (asked, events) = run(vec![mods], &[]);
        assert_eq!(asked, paths(&[r"C:\Larp\mods\ViceHook.dll"]));
        assert_eq!(
            events,
            [
                loaded(r"C:\Larp\mods\ViceHook.dll"),
                left(r"C:\Larp\mods\Kerosene.asi", r"C:\Larp\mods\ViceHook.dll"),
                left(r"C:\Larp\mods\ViceMenu.asi", r"C:\Larp\mods\ViceHook.dll"),
            ]
        );
    }

    #[test]
    fn when_vicehook_fails_to_load_larp_loads_the_asi_itself_as_before() {
        // ViceHook.dll missing a dependency (126): nothing will load its folder's
        // .asi, so larp tries each, after the host, as it did without a host.
        let mods = folder(r"C:\Larp\mods", &["ViceMenu.asi", "ViceHook.dll", "Trainer.asi"]);
        let (asked, events) = run(vec![mods], &["ViceHook.dll"]);
        assert_eq!(
            asked,
            paths(&[r"C:\Larp\mods\ViceHook.dll", r"C:\Larp\mods\Trainer.asi", r"C:\Larp\mods\ViceMenu.asi"])
        );
        assert_eq!(
            events,
            [
                ModEvent::Failed(PathBuf::from(r"C:\Larp\mods\ViceHook.dll"), 126),
                loaded(r"C:\Larp\mods\Trainer.asi"),
                loaded(r"C:\Larp\mods\ViceMenu.asi"),
            ]
        );
    }

    #[test]
    fn the_dlls_of_a_host_folder_still_load_in_name_order() {
        let mods = folder(r"C:\Larp\mods", &["zeta.dll", "Kerosene.asi", "ViceHook.dll", "alpha.dll"]);
        let (asked, _) = run(vec![mods], &[]);
        // Byte order, as before: upper case sorts before lower case.
        assert_eq!(
            asked,
            paths(&[r"C:\Larp\mods\ViceHook.dll", r"C:\Larp\mods\alpha.dll", r"C:\Larp\mods\zeta.dll"])
        );
    }

    #[test]
    fn the_host_is_found_whatever_its_case() {
        let mods = folder(r"C:\Larp\mods", &["vicehook.DLL", "Kerosene.ASI"]);
        let (_, events) = run(vec![mods], &[]);
        assert_eq!(
            events,
            [loaded(r"C:\Larp\mods\vicehook.DLL"), left(r"C:\Larp\mods\Kerosene.ASI", r"C:\Larp\mods\vicehook.DLL")]
        );
    }

    #[test]
    fn without_a_host_every_dll_and_asi_is_loaded_as_before() {
        let mods = folder(r"C:\Larp\mods", &["worldsmith.dll", "Trainer.asi"]);
        let (asked, events) = run(vec![mods], &["worldsmith.dll"]);
        assert_eq!(asked, paths(&[r"C:\Larp\mods\Trainer.asi", r"C:\Larp\mods\worldsmith.dll"]));
        assert_eq!(
            events,
            [loaded(r"C:\Larp\mods\Trainer.asi"), ModEvent::Failed(PathBuf::from(r"C:\Larp\mods\worldsmith.dll"), 126)]
        );
    }

    #[test]
    fn a_host_leaves_only_the_asi_of_its_own_folder() {
        // ViceHook loads the .asi beside it, not those of the other mods folders.
        let root = folder(r"C:\Larp\mods", &["ViceHook.dll", "Kerosene.asi", "helper.dll"]);
        let local = folder(r"C:\Users\me\AppData\Local\larp\mods", &["Other.asi"]);
        let (_, events) = run(vec![root, local], &[]);
        assert_eq!(
            events,
            [
                loaded(r"C:\Larp\mods\ViceHook.dll"),
                loaded(r"C:\Larp\mods\helper.dll"),
                left(r"C:\Larp\mods\Kerosene.asi", r"C:\Larp\mods\ViceHook.dll"),
                loaded(r"C:\Users\me\AppData\Local\larp\mods\Other.asi"),
            ]
        );
    }

    #[test]
    fn a_duplicate_host_larp_skips_does_not_leave_its_folders_asi() {
        // The second ViceHook.dll is skipped as a duplicate, so it loads nothing:
        // the .asi beside it is loaded by larp.
        let root = folder(r"C:\Larp\mods", &["ViceHook.dll"]);
        let bin = folder(r"C:\Larp\bin\mods", &["ViceHook.dll", "Plugin.asi"]);
        let (_, events) = run(vec![root, bin], &[]);
        assert_eq!(events, [loaded(r"C:\Larp\mods\ViceHook.dll"), loaded(r"C:\Larp\bin\mods\Plugin.asi")]);
    }

    #[test]
    fn a_file_name_seen_in_an_earlier_folder_is_skipped() {
        let root = folder(r"C:\Larp\mods", &["ViceHook.dll", "Kerosene.asi"]);
        let local = folder(r"C:\Users\me\AppData\Local\larp\mods", &["kerosene.asi", "worldsmith.dll"]);
        let (_, events) = run(vec![root, local], &[]);
        assert_eq!(
            events,
            [
                loaded(r"C:\Larp\mods\ViceHook.dll"),
                left(r"C:\Larp\mods\Kerosene.asi", r"C:\Larp\mods\ViceHook.dll"),
                loaded(r"C:\Users\me\AppData\Local\larp\mods\worldsmith.dll"),
            ]
        );
    }
}

#[cfg(test)]
mod fg_choice_tests {
    use super::*;

    const LEFT: FgChoice = FgChoice { streamline: false, warn: None };

    #[test]
    fn without_the_unlocker_nothing_is_picked_or_warned_of() {
        for backend_named in [false, true] {
            for streamline in [false, true] {
                for proxy in [false, true] {
                    assert_eq!(
                        fg_choice(false, backend_named, streamline, proxy),
                        LEFT,
                        "backend named {backend_named}, Streamline {streamline}, proxy {proxy}"
                    );
                }
            }
        }
    }

    #[test]
    fn a_backend_the_user_named_is_never_replaced() {
        for streamline in [false, true] {
            assert_eq!(fg_choice(true, true, streamline, true), LEFT, "Streamline {streamline}");
            assert_eq!(
                fg_choice(true, true, streamline, false),
                FgChoice { streamline: false, warn: Some(Missing::Proxy) },
                "Streamline {streamline}"
            );
        }
    }

    #[test]
    fn streamline_is_picked_with_the_unlocker_when_both_are_found() {
        assert_eq!(fg_choice(true, false, true, true), FgChoice { streamline: true, warn: None });
    }

    #[test]
    fn what_is_missing_is_warned_of_and_the_backend_left() {
        assert_eq!(fg_choice(true, false, false, true), FgChoice { streamline: false, warn: Some(Missing::Streamline) });
        assert_eq!(fg_choice(true, false, true, false), FgChoice { streamline: false, warn: Some(Missing::Proxy) });
        assert_eq!(fg_choice(true, false, false, false), FgChoice { streamline: false, warn: Some(Missing::Both) });
    }

    #[test]
    fn streamline_is_picked_in_one_combination_of_sixteen() {
        let mut picked = 0;
        for bits in 0..16u32 {
            let on = |bit: u32| bits & (1 << bit) != 0;
            let choice = fg_choice(on(0), on(1), on(2), on(3));
            // Never both a pick and a warning.
            assert!(!(choice.streamline && choice.warn.is_some()), "{bits:04b}");
            picked += u32::from(choice.streamline);
        }
        assert_eq!(picked, 1);
    }

    fn missed(file: &'static str, searched: &[&str]) -> larp_hle::slfg::MissingFile {
        larp_hle::slfg::MissingFile { file, searched: searched.iter().map(PathBuf::from).collect() }
    }

    #[test]
    fn the_warning_names_the_missing_streamline_file_and_its_folders() {
        let streamline = missed("sl.interposer.dll", &[r"C:\larp\bin\streamline", r"C:\larp\bin\dlss"]);
        let text = fg_warning(Missing::Streamline, Some(&streamline), &[]);
        assert!(text.contains("Streamline's sl.interposer.dll was not found"), "{text}");
        assert!(text.contains(r"C:\larp\bin\streamline, C:\larp\bin\dlss"), "{text}");
        assert!(text.contains("LARP_STREAMLINE_DIR"), "{text}");
        assert!(!text.contains("winmm.dll"), "{text}");
        assert_eq!(text.lines().count(), 2, "{text}");
    }

    #[test]
    fn the_warning_names_a_missing_plugin_in_the_folder_found() {
        let streamline = missed("sl.dlss_g.dll", &[r"D:\sl"]);
        let text = fg_warning(Missing::Streamline, Some(&streamline), &[]);
        assert!(text.contains(r"Streamline's sl.dlss_g.dll was not found (looked in: D:\sl)"), "{text}");
    }

    #[test]
    fn the_warning_names_the_missing_proxy_and_where_it_was_looked_for() {
        let proxy = [PathBuf::from(r"C:\larp\bin\mfg\winmm.dll"), PathBuf::from(r"C:\larp\mfg\winmm.dll")];
        let text = fg_warning(Missing::Proxy, None, &proxy);
        assert!(text.contains(r"looked for: C:\larp\bin\mfg\winmm.dll, C:\larp\mfg\winmm.dll"), "{text}");
        assert!(text.contains("LARP_MFG_UNLOCKER_DLL"), "{text}");
        assert!(!text.contains("Streamline"), "{text}");
        assert_eq!(text.lines().count(), 2, "{text}");
    }

    #[test]
    fn the_warning_of_both_says_each_and_what_to_do_on_indented_lines() {
        let streamline = missed("sl.interposer.dll", &[r"C:\larp\bin\streamline"]);
        let proxy = [PathBuf::from(r"C:\larp\bin\mfg\winmm.dll")];
        let text = fg_warning(Missing::Both, Some(&streamline), &proxy);
        let lines: Vec<&str> = text.lines().collect();
        assert_eq!(lines.len(), 4, "{text}");
        assert!(lines[0].contains("winmm.dll") && lines[2].contains("Streamline's sl.interposer.dll"), "{text}");
        assert!(!lines[0].starts_with(' ') && lines[1..].iter().all(|l| l.starts_with("  ")), "{text}");
    }

    #[test]
    fn builtin_short_circuit_respects_explicit_dll_and_ampere_turing() {
        use larp_hle::mfg::Arch;
        assert!(should_use_builtin_unlocker(false, false, Arch::Ada));
        assert!(should_use_builtin_unlocker(false, false, Arch::Blackwell));
        assert!(!should_use_builtin_unlocker(false, false, Arch::AmpereTuring));
        assert!(!should_use_builtin_unlocker(false, true, Arch::Ada));
        assert!(!should_use_builtin_unlocker(false, true, Arch::Blackwell));
        assert!(!should_use_builtin_unlocker(true, false, Arch::Ada));
    }

    #[test]
    fn mfg_candidates_falls_back_to_winmm_beside_exe() {
        if larp_core::config::env_path("LARP_MFG_UNLOCKER_DLL").is_some() {
            return;
        }
        let cands = mfg_candidates();
        if let Ok(exe) = std::env::current_exe()
            && let Some(bin_dir) = exe.parent()
        {
            assert_eq!(cands.last(), Some(&bin_dir.join("winmm.dll")));
        }
    }
}
