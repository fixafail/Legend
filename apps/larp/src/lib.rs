//! `larp`: the command-line front end.
//!
//! Every command reads the user's own files and writes only to stdout or to
//! the user's cache directory (outside the repository).

mod advisor;
mod agility;
mod census;
mod copyback;
mod header;
mod heap_events;
mod hooks;
mod host_name;
mod hud_virtual;
mod inspect;
mod mips;
mod mods;
#[cfg(windows)]
mod nvprofile;
mod onewriter;
mod pieces;
mod prewarm;
mod precompile;
mod run;
mod shader;
mod startup_report;
mod subrender;
mod translate;
mod ziplogs;

use std::path::{Path, PathBuf};

use anyhow::Result;
use clap::{Parser, Subcommand, ValueEnum};

pub use agility::{D3D12SDKPath, D3D12SDKVersion, choose as choose_agility};

/// Build commit identifier baked by `apps/larp/build.rs`, shared with the launcher's
/// prewarm stamp check so shader pre-warming re-runs automatically after translator updates.
pub const COMMIT_BUILT: &str = env!("LARP_COMMIT_BUILT");

/// A known default/undersized DRS setting can cause device loss on shader-heavy routes.
/// Keep the existing 1024 MiB option and distinguish an unreadable profile from a default.
pub fn small_nvidia_heap(read: Option<Option<u32>>) -> bool {
    read.is_some_and(|mb| mb.is_none_or(|value| value < 1024))
}

pub fn native_nvidia_profiles() -> bool {
    cfg!(windows) && header::system().wine.is_none()
}

/// What `read` finds of NVIDIA's driver profiles, where the host has any of its own
/// (`native`, [`native_nvidia_profiles`]); elsewhere NVAPI is not loaded for it at all.
#[cfg_attr(not(windows), allow(dead_code))]
fn from_native_profiles<T>(native: bool, read: impl FnOnce() -> Option<T>) -> Option<T> {
    if native { read() } else { None }
}

/// Silent read-only query of the running executable's NVIDIA DRS shader heap (in MiB).
/// Returns `None` on non-NVIDIA GPUs or when NVAPI is unavailable, `Some((None, _))` when the
/// driver's 512 MiB default applies, and `Some((Some(mb), same_profile))` when configured.
#[cfg(windows)]
pub fn query_nvidia_shader_heap_mb() -> Option<(Option<u32>, bool)> {
    nvprofile::query_own_heap_mb()
}

#[cfg(not(windows))]
pub fn query_nvidia_shader_heap_mb() -> Option<(Option<u32>, bool)> {
    None
}

#[derive(Parser)]
#[command(
    name = "larp",
    version,
    about = "Run an Xbox Series title natively on Windows"
)]
struct Cli {
    /// Display language (e.g. en, de, fr, es, pl, pt-BR, ru, tr, zh-CN, zh-TW, auto).
    #[arg(long, global = true, value_name = "TAG")]
    lang: Option<String>,
    #[command(subcommand)]
    command: Command,
}

#[derive(Subcommand)]
enum Command {
    /// Build a local native NVIDIA pipeline cache offline from recorded lists.
    Precompile(precompile::Args),
    /// Summarise one PE image: headers, sections, imports, TLS, build id.
    Inspect {
        file: PathBuf,
        /// List every imported function.
        #[arg(long)]
        imports: bool,
        /// List every exported function.
        #[arg(long)]
        exports: bool,
    },
    /// Aggregate the imports of every PE image under the given paths and
    /// show which ones our runtime covers. Defaults to the game directory
    /// (`LARP_GAME_DIR`).
    Census {
        paths: Vec<PathBuf>,
        /// Do not count host pass-through as covered.
        #[arg(long)]
        strict: bool,
        /// List every missing `dll!function`, most used first.
        #[arg(long)]
        missing: bool,
    },
    /// List the `dll!export` pairs an import library describes.
    LibExports {
        lib: PathBuf,
        /// List every export, not just per-DLL counts.
        #[arg(long)]
        list: bool,
    },
    /// Find shader containers in files or directories (also inside engine
    /// archives, if uncompressed) and report their layout.
    ShaderInfo {
        paths: Vec<PathBuf>,
        /// Print one line per container found.
        #[arg(long)]
        verbose: bool,
        /// Also list the decoded native instructions (implies --verbose).
        #[arg(long)]
        disasm: bool,
    },
    /// Run every shader found (containers, SGD5 files) through the
    /// translator and report what it cannot handle yet.
    Translate {
        paths: Vec<PathBuf>,
        /// Check emitted DXIL with dxil.dll's validator (`LARP_DXIL`,
        /// else the newest Windows SDK's).
        #[arg(long)]
        validate: bool,
        /// Also create a host D3D12 pipeline for each emitted shader.
        #[arg(long)]
        pipelines: bool,
        /// Print one line per program and outcome.
        #[arg(long)]
        list: bool,
        /// Worker threads (default: every logical core).
        #[arg(long)]
        jobs: Option<std::num::NonZeroUsize>,
    },
    /// Pre-translate console shaders from the game directory into the host disk
    /// shader cache (`LARP_CACHE_DIR/shaders`) before launching the title.
    Prewarm {
        /// Read-only game directory or shader archive (`shaders.rpf`).
        path: PathBuf,
        /// Worker threads (default: CPU count with two spare above four, capped by physical RAM).
        #[arg(long)]
        jobs: Option<std::num::NonZeroUsize>,
    },
    /// Prepare, map and bind a title executable; with --execute, run it.
    Run {
        exe: PathBuf,
        /// What unimplemented imports do when called.
        #[arg(long, value_enum, default_value_t = Unimplemented::Trap)]
        unimplemented: Unimplemented,
        /// Disable host pass-through (everything must be implemented by us).
        #[arg(long)]
        strict: bool,
        /// Actually start the title. Without it, stop after binding.
        #[arg(long)]
        execute: bool,
        /// The console model the title sees (device type, memory). Without
        /// it, the one chosen in the settings menu, else Series X.
        #[arg(long, value_enum)]
        console: Option<Console>,
        /// The title's budget for streamed memory (texture levels and
        /// geometry) in MB, in place of the one it sets for the console it
        /// sees: for a card with less memory than that console. Lower
        /// only. "title" keeps the game's budget and disables automatic mip reductions.
        #[arg(long, value_name = "MB|title", value_parser = parse_stream_budget)]
        stream_budget: Option<StreamBudget>,
        /// The budget of the card's memory the layer goes by, in MB, in
        /// place of the system's where it is lower: for a card other
        /// programs share, or to run as a smaller card.
        #[arg(long, value_name = "MB", value_parser = parse_budget_mb)]
        card_budget: Option<u64>,
        /// Arguments for the title, after `--` (it reads the whole command
        /// line; a title that relaunches itself passes some).
        #[arg(last = true)]
        title_args: Vec<String>,
    },
    /// Show the paths the environment gives (`LARP_GAME_DIR`,
    /// `LARP_CACHE_DIR`, `LARP_DATA_DIR`) and check them.
    Config,
    /// Bundle the latest logs and settings into a ZIP. Review it for personal information before sharing.
    ZipLogs,
    /// Report startup timings from the latest play.log without starting the game.
    StartupReport {
        /// Use a specific log instead of looking in the usual logs folders.
        #[arg(long, value_name = "FILE")]
        log: Option<PathBuf>,
    },
    /// Inspect or set NVIDIA's shader heap (driver setting `0x001ABC0F`) to
    /// 1024 or 2048 MiB to prevent `0x887A0005` Device Lost crashes.
    #[cfg(windows)]
    NvProfile {
        /// Set the shader heap to 1024 or 2048 MiB (requires Administrator).
        #[arg(long, value_name = "MB")]
        mb: Option<u32>,
        /// Repair only this executable's effective profile. Never include sibling applications.
        #[arg(long, requires = "mb", conflicts_with_all = ["remove", "exes"])]
        current_only: bool,
        /// Remove the "Larp (shader heap)" profile (requires Administrator).
        #[arg(long, conflicts_with_all = ["mb", "exes"])]
        remove: bool,
        /// Extra executables to check by name or full path; --mb installs by basename.
        #[arg(long = "exe", value_name = "EXE")]
        exes: Vec<String>,
    },
}

#[derive(Clone, Copy, ValueEnum)]
enum Unimplemented {
    Trap,
    Zero,
}

#[derive(Clone, Copy, PartialEq, Eq, ValueEnum)]
enum Console {
    SeriesX,
    SeriesS,
}

// Legend[FAC] (FiXaFAiL): title is a policy, never a magic size in MiB.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum StreamBudget {
    Title,
    MiB(u64),
}

fn parse_stream_budget(value: &str) -> Result<StreamBudget, String> {
    match value {
        "title" => Ok(StreamBudget::Title),
        _ => parse_budget_mb(value).map(StreamBudget::MiB),
    }
}

#[test]
fn title_is_not_an_auto_or_numeric_pool_limit() {
    assert_eq!(parse_stream_budget("title"), Ok(StreamBudget::Title));
    assert_eq!(parse_stream_budget("2418"), Ok(StreamBudget::MiB(2418)));
    assert!(parse_stream_budget("0").is_err());
    assert!(parse_stream_budget("unknown").is_err());
}
const MAX_BUDGET_MB: u64 = 1_048_576;

fn parse_budget_mb(value: &str) -> Result<u64, String> {
    let mb = value
        .parse::<u64>()
        .map_err(|_| format!("budget must be a positive integer in MB (1..={MAX_BUDGET_MB})"))?;
    if (1..=MAX_BUDGET_MB).contains(&mb) {
        Ok(mb)
    } else {
        Err(format!(
            "budget must be a positive integer in MB (1..={MAX_BUDGET_MB})"
        ))
    }
}

pub fn run_cli() -> Result<()> {
    agility::choose();
    larp_core::logging::init();
    larp_tracy::thread_name("larp-main");
    larp_tracy::wait_for_profiler();
    let cli = Cli::parse();
    larp_core::i18n::initialize(cli.lang.as_deref());
    match cli.command {
        Command::Inspect {
            file,
            imports,
            exports,
        } => inspect::run(&file, imports, exports),
        Command::Census {
            paths,
            strict,
            missing,
        } => census::run(paths, strict, missing),
        Command::LibExports { lib, list } => inspect::lib_exports(&lib, list),
        Command::ShaderInfo {
            paths,
            verbose,
            disasm,
        } => shader::run(paths, verbose || disasm, disasm),
        Command::Translate {
            paths,
            validate,
            pipelines,
            list,
            jobs,
        } => {
            // `LARP_VIEW_LIMIT=<null slot>`: translate as on a host whose view heap is capped
            // there, with the end of the title's slots that follows from it.
            if let Some(n) = view_limit_from_env(std::env::var("LARP_VIEW_LIMIT").ok().as_deref()) {
                larp_hle::translate_as_host(n);
            }
            translate::run(paths, validate, pipelines, list, jobs.map(std::num::NonZeroUsize::get))
        }
        Command::Precompile(args) => precompile::run(args),
        Command::Prewarm { path, jobs } => {
            prewarm::run(path, jobs.map(std::num::NonZeroUsize::get))
        }
        Command::Run {
            exe,
            unimplemented,
            strict,
            execute,
            console,
            stream_budget,
            card_budget,
            title_args,
        } => {
            // A title that was started again: the old process must be gone first. It is still
            // there for seconds while its title saves, and until then it holds the mods' files
            // and writes the menu's, the driver's records and the log.
            larp_hle::modules::lifecycle::wait_for_previous().map_err(anyhow::Error::msg)?;
            // The log's first lines: which larp this is and what it runs on.
            let title_streaming = stream_budget == Some(StreamBudget::Title);
            let limit = match stream_budget {
                Some(StreamBudget::MiB(mb)) => Some(mb),
                _ => None,
            };
            let mut opts = run_options(unimplemented, strict, execute, console, limit, card_budget, title_args.len());
            if title_streaming {
                opts.push_str(" --stream-budget title");
            }
            header::print(&opts);
            // Save the real executable path, then apply the mod alias before
            // querying the driver. Loading `nvapi64.dll` can pull in a
            // `winmm.dll` proxy beside larp.exe as its own dependency.
            // A proxy or mod reads the process' name once, in its
            // `DllMain`, so `LARP_HOST_NAME` (see `host_name::apply`) has to
            // be in place by then, or a patch gated on that name stays off.
            #[cfg(windows)]
            let own = nvprofile::own_path();
            #[cfg(windows)]
            let own_exe = own
                .as_ref()
                .ok()
                .map(std::path::PathBuf::from)
                .or_else(|| std::env::current_exe().ok());
            #[cfg(not(windows))]
            let own_exe: Option<std::path::PathBuf> = None;
            let host = execute.then(host_name::apply);
            #[cfg(windows)]
            let read = from_native_profiles(native_nvidia_profiles(), || nvprofile::startup_heap(own));
            #[cfg(not(windows))]
            let read: Option<(Option<u32>, bool)> = None;
            let heap = read.map(|(mb, _)| mb);
            // Direct "run --execute" bypasses the GUI (including the benchmark bridge).
            // Do not write driver settings from the game. A hybrid PC may have NVAPI
            // installed even when DXGI actually selects a different vendor.
            if execute && small_nvidia_heap(heap) && native_nvidia_profiles()
                && larp_gpu::adapter::preflight().is_ok_and(|gpu| gpu.vendor == 0x10de)
            {
                anyhow::bail!(
                    "NVIDIA shader heap below 1024 MiB. Repair this executable in the launcher or run this same EXE as administrator with nv-profile --mb 2048 --current-only."
                );
            }
            larp_hle::settings::shader_heap_is(heap);
            // The start options chosen in the settings menu, where the
            // environment and the command line leave them.
            let (stored, card_budget) = run::menu_choices(&exe, limit, card_budget);
            larp_gpu::pager::use_title_streaming(title_streaming);
            let stream_budget = if title_streaming { None } else { stored };
            if let Some(host) = host {
                advisor::check(
                    read.and_then(|(mb, same_profile)| same_profile.then_some(mb)),
                    own_exe.as_deref(),
                );
                mods::load_all(host);
            }
            run::run(
                &exe,
                unimplemented,
                strict,
                execute,
                console,
                stream_budget,
                card_budget,
                &title_args,
            )
        }
        Command::Config => show_config(),
        Command::ZipLogs => ziplogs::run(),
        Command::StartupReport { log } => startup_report::run(log),
        #[cfg(windows)]
        Command::NvProfile { mb, current_only, remove, exes } => {
            if remove {
                nvprofile::remove()
            } else if let Some(mb) = mb {
                if current_only {
                    return nvprofile::install_current(mb);
                }
                let names = nvprofile::exe_names(Some(&nvprofile::own_name()), &exes);
                nvprofile::install(mb, &names)
            } else {
                nvprofile::status(&exes)
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{describe_game_dir, parse_budget_mb, title_profile_paths, Cli};
    use clap::Parser;

    #[test]
    fn only_a_known_default_or_small_heap_requires_repair() {
        for reading in [Some(None), Some(Some(0)), Some(Some(512)), Some(Some(1023))] {
            assert!(super::small_nvidia_heap(reading));
        }
        for reading in [None, Some(Some(1024)), Some(Some(2048)), Some(Some(4096))] {
            assert!(!super::small_nvidia_heap(reading));
        }
    }

    #[test]
    fn driver_profiles_are_read_only_where_the_host_has_its_own() {
        assert_eq!(super::from_native_profiles(true, || Some(7)), Some(7));
        assert_eq!(super::from_native_profiles(false, || -> Option<u32> { panic!("NVAPI asked under Wine") }), None);
    }

    #[cfg(windows)]
    #[test]
    fn scoped_heap_repair_cannot_change_other_exe_names_or_remove_a_profile() {
        let parse = |args: &[&str]| Cli::try_parse_from(["larp", "nv-profile", "--current-only"].into_iter().chain(args.iter().copied()));
        assert!(parse(&["--mb", "2048"]).is_ok());
        assert!(parse(&[]).is_err());
        assert!(parse(&["--mb", "2048", "--exe", "other.exe"]).is_err());
        assert!(parse(&["--remove"]).is_err());
    }

    #[test]
    fn budget_parser_accepts_positive_values_without_shift_overflow() {
        assert_eq!(parse_budget_mb("1").unwrap(), 1);
        assert_eq!(parse_budget_mb("1048576").unwrap(), 1_048_576);
        assert!(parse_budget_mb("0").is_err());
        assert!(parse_budget_mb("1048577").is_err());
        assert!(parse_budget_mb("18446744073709551615").is_err());
    }

    #[test]
    fn run_budgets_reject_zero_and_values_above_one_tib() {
        for option in ["--stream-budget", "--card-budget"] {
            for value in ["0", "1048577"] {
                let parsed = Cli::try_parse_from(["larp", "run", "game.exe", option, value]);
                assert!(parsed.is_err(), "{option} {value} should be rejected");
            }
        }
        assert!(Cli::try_parse_from([
            "larp",
            "run",
            "game.exe",
            "--stream-budget",
            "1048576",
            "--card-budget",
            "1"
        ])
        .is_ok());
    }

    #[cfg(windows)]
    #[test]
    fn nv_profile_remove_rejects_install_and_executable_arguments() {
        for args in [["--mb", "1024"], ["--exe", "other.exe"]] {
            let parsed = Cli::try_parse_from(["larp", "nv-profile", "--remove", args[0], args[1]]);
            assert_eq!(
                parsed.err().unwrap().kind(),
                clap::error::ErrorKind::ArgumentConflict
            );
        }
        assert!(Cli::try_parse_from(["larp", "nv-profile", "--remove"]).is_ok());
        assert!(
            Cli::try_parse_from(["larp", "nv-profile", "--mb", "1024", "--exe", "other.exe"])
                .is_ok()
        );
    }

    #[test]
    fn config_distinguishes_a_game_file_from_its_directory() {
        let dir = std::path::Path::new(env!("CARGO_MANIFEST_DIR"));
        assert_eq!(describe_game_dir(Some(dir)), dir.display().to_string());
        assert!(describe_game_dir(Some(&dir.join("Cargo.toml"))).contains("expected a directory"));
    }

    #[test]
    fn config_resolves_title_specific_save_and_storage_paths() {
        let data_dir = std::path::PathBuf::from("data");
        let manifest = "<Game><TitleId>7952987A</TitleId></Game>";
        let (title_id, profile, saves, storage) =
            title_profile_paths(&data_dir, manifest).expect("manifest has a title id");
        assert_eq!(title_id, 0x7952_987A);
        assert_eq!(profile, data_dir.join("7952987A"));
        assert_eq!(saves, profile.join("saves"));
        assert_eq!(storage, profile.join("storage"));
    }

    #[test]
    fn config_does_not_guess_save_paths_without_a_title_id() {
        assert!(title_profile_paths(std::path::Path::new("data"), "<Game/>").is_none());
    }
}

/// `larp run`'s options in words, for the log's `launch` line: the ones
/// given, without the title's path or its arguments' text.
fn run_options(
    unimplemented: Unimplemented,
    strict: bool,
    execute: bool,
    console: Option<Console>,
    stream_budget: Option<u64>,
    card_budget: Option<u64>,
    title_args: usize,
) -> String {
    let mut options = Vec::new();
    match console {
        Some(Console::SeriesX) => options.push("--console series-x".to_owned()),
        Some(Console::SeriesS) => options.push("--console series-s".to_owned()),
        None => options.push("no --console (the settings menu's choice, else Series X)".to_owned()),
    }
    if execute {
        options.push("--execute".to_owned());
    }
    if strict {
        options.push("--strict".to_owned());
    }
    if matches!(unimplemented, Unimplemented::Zero) {
        options.push("--unimplemented zero".to_owned());
    }
    if let Some(mb) = stream_budget {
        options.push(format!("--stream-budget {mb}"));
    }
    if let Some(mb) = card_budget {
        options.push(format!("--card-budget {mb}"));
    }
    if title_args > 0 {
        options.push(format!("{title_args} arguments for the title"));
    }
    options.join(" ")
}

#[cfg(test)]
#[test]
fn run_options_are_said_without_the_titles_path() {
    assert_eq!(
        run_options(Unimplemented::Trap, false, true, Some(Console::SeriesS), None, Some(6144), 0),
        "--console series-s --execute --card-budget 6144"
    );
    assert_eq!(
        run_options(Unimplemented::Zero, true, false, None, Some(2500), None, 2),
        "no --console (the settings menu's choice, else Series X) --strict --unimplemented zero --stream-budget 2500 2 arguments for the title"
    );
}

fn describe_game_dir(path: Option<&std::path::Path>) -> String {
    match path {
        Some(p) if p.is_dir() => p.display().to_string(),
        Some(p) if p.is_file() => format!("{}  (expected a directory, got a file)", p.display()),
        Some(p) => format!("{}  (does not exist)", p.display()),
        None => "(not set)".to_owned(),
    }
}

fn title_profile_paths(
    data_dir: &Path,
    manifest: &str,
) -> Option<(u32, PathBuf, PathBuf, PathBuf)> {
    let title_id = larp_hle::runtime::Title::from_manifest(manifest).id;
    (title_id != 0).then(|| {
        let profile = data_dir.join(format!("{title_id:08X}"));
        (
            title_id,
            profile.clone(),
            profile.join("saves"),
            profile.join("storage"),
        )
    })
}

fn show_config() -> Result<()> {
    let cfg = larp_core::Config::load()?;
    let game = describe_game_dir(cfg.game_dir.as_deref());
    let tag = larp_core::i18n::language();
    let lang_name = larp_core::i18n::language_name(tag).unwrap_or(tag);
    println!("language    : {tag} ({lang_name})");
    println!("game_dir    : {game}");
    println!("cache_dir   : {}", cfg.cache_dir.display());
    println!("data_dir    : {}", cfg.data_dir.display());
    let title_paths = cfg
        .game_dir
        .as_deref()
        .and_then(|dir| std::fs::read_to_string(dir.join("MicrosoftGame.config")).ok())
        .and_then(|manifest| title_profile_paths(&cfg.data_dir, &manifest));
    if let Some((title_id, profile, saves, storage)) = title_paths {
        println!("title_id    : {title_id:08X}");
        println!("profile_dir : {}", profile.display());
        println!("saves_dir   : {}", saves.display());
        println!("storage_dir : {}", storage.display());
    } else {
        println!(
            "save_paths  : (unresolved; LARP_GAME_DIR must contain MicrosoftGame.config with Game/TitleId)"
        );
    }
    for p in cfg.game_dir.iter().chain([&cfg.cache_dir, &cfg.data_dir]) {
        if let Err(e) = larp_core::ensure_outside_repo(p) {
            println!("POLICY VIOLATION: {e}");
        }
    }
    Ok(())
}

#[cfg(test)]
#[test]
fn translate_requires_a_positive_worker_count() {
    let zero = Cli::try_parse_from(["larp", "translate", "--jobs", "0"]);
    assert_eq!(zero.err().unwrap().kind(), clap::error::ErrorKind::ValueValidation);
    assert!(Cli::try_parse_from(["larp", "translate", "--jobs", "1"]).is_ok());
    assert!(Cli::try_parse_from(["larp", "translate"]).is_ok());
}

/// Paths given on the command line, or the game directory (`LARP_GAME_DIR`).
pub(crate) fn default_paths(paths: Vec<PathBuf>) -> Result<Vec<PathBuf>> {
    use anyhow::Context;

    let paths = if paths.is_empty() {
        vec![larp_core::Config::load()?.game_dir.context("no paths given and LARP_GAME_DIR is not set")?]
    } else {
        paths
    };
    for root in &paths {
        std::fs::metadata(root).with_context(|| format!("opening scan root {}", root.display()))?;
    }
    Ok(paths)
}

#[cfg(test)]
#[test]
fn scans_report_a_missing_root_even_when_another_exists() {
    let file = PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("Cargo.toml");
    let missing = file.join("missing");
    assert!(default_paths(vec![file.clone()]).is_ok());
    let err = default_paths(vec![file, missing.clone()]).unwrap_err();
    assert!(err.to_string().contains(&*missing.to_string_lossy()));
}

/// Parses the diagnostic null-slot override. Trim shell-added whitespace, as other LARP switches do.
fn view_limit_from_env(value: Option<&str>) -> Option<u32> {
    value.and_then(|value| value.trim().parse().ok())
}

#[cfg(test)]
mod view_limit_tests {
    use super::view_limit_from_env;

    #[test]
    fn view_limit_accepts_shell_whitespace() {
        assert_eq!(view_limit_from_env(Some(" 1024 ")), Some(1024));
        assert_eq!(view_limit_from_env(Some("1024 ")), Some(1024));
        assert_eq!(view_limit_from_env(Some("\t1024\n")), Some(1024));
    }

    #[test]
    fn view_limit_ignores_missing_or_invalid_values() {
        for value in [None, Some(""), Some("   "), Some("abc"), Some("4294967296")] {
            assert_eq!(view_limit_from_env(value), None, "{value:?}");
        }
    }
}
