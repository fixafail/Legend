//! What `tests/shadow_atlas.rs` and `tests/lamp_shadow_fix.rs` share: the seven replacements of
//! the ray-traced local shadows' atlas and their three forms (`shaders/replace/
//! shadow_atlas_layout.hlsli`), read as the build compiles them.
//!
//! The forms are one source each, chosen by macros: the console's (none), the layout
//! (`LARP_SHADOW_ATLAS_LAYOUT`) and the lamp fix (that and `LARP_LAMP_SHADOW_FIX`). The tests read
//! each form as the compiler's preprocessor (`dxc -P`, the compiler the build uses) leaves it, so
//! what they check is the text the compiler gets. Without dxc (it is not found by `DXC`, the Windows
//! Kits or `PATH`) the tests that need it say so and pass; `LARP_REQUIRE_DXC=1` makes that a failure.

#![allow(dead_code)]

use std::path::{Path, PathBuf};
use std::process::Command;

/// The seven programs of the atlas, as `larp_shader::emit::SHADOW_ATLAS_REPLACEMENTS` names them.
pub const PROGRAMS: [&str; 7] = [
    "96ccb14ef981fd85",
    "0e64f14fae060d04",
    "002e93a6cc2aa355",
    "07c93bfb77fecebb",
    "dbdbf36298727135",
    "b1eb5db361c10621",
    "c07823591d4c66c0",
];

/// The forms of the atlas, as the build names its folders for them.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Form {
    Console,
    Layout,
    Lamp,
}

impl Form {
    fn defines(self) -> &'static [&'static str] {
        match self {
            Form::Console => &[],
            Form::Layout => &["-DLARP_SHADOW_ATLAS_LAYOUT=1"],
            Form::Lamp => &["-DLARP_SHADOW_ATLAS_LAYOUT=1", "-DLARP_LAMP_SHADOW_FIX=1"],
        }
    }
}

pub fn replace_dir() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../../shaders/replace")
}

/// The source of program `hash` as it is in the repository.
pub fn source(hash: &str) -> String {
    let path = replace_dir().join(format!("{hash}.compute.hlsl"));
    std::fs::read_to_string(&path).unwrap_or_else(|e| panic!("{}: {e}", path.display()))
}

/// The compiler the build uses (`apps/larp/build.rs`): `DXC`, else the newest of the Windows Kits,
/// else `dxc` on the path.
pub fn dxc() -> Option<PathBuf> {
    if let Some(named) = std::env::var_os("DXC").filter(|d| !d.is_empty()) {
        return Some(named.into());
    }
    let kits = Path::new(r"C:\Program Files (x86)\Windows Kits\10\bin");
    let mut found: Vec<PathBuf> = std::fs::read_dir(kits)
        .into_iter()
        .flatten()
        .flatten()
        .map(|v| v.path().join("x64").join("dxc.exe"))
        .filter(|exe| exe.is_file())
        .collect();
    found.sort();
    if let Some(newest) = found.pop() {
        return Some(newest);
    }
    let probe = Command::new("dxc").arg("--version").output().ok()?;
    probe.status.success().then(|| PathBuf::from("dxc"))
}

/// The compiler, or `None` after saying why a test reads nothing (a failure with
/// `LARP_REQUIRE_DXC=1`).
pub fn need_dxc() -> Option<PathBuf> {
    let found = dxc();
    if found.is_none() {
        assert!(
            std::env::var_os("LARP_REQUIRE_DXC").is_none_or(|v| v.is_empty() || v == "0"),
            "LARP_REQUIRE_DXC is set and no dxc was found (DXC, the Windows Kits, PATH)"
        );
        eprintln!(
            "no dxc found (DXC, the Windows Kits, PATH): the forms of the replacements are not read"
        );
    }
    found
}

// Several tests in one process can preprocess the same shader and form
// concurrently. Keep each invocation's output private through read and removal.
fn expanded_path(hash: &str, form: Form) -> PathBuf {
    use std::sync::atomic::{AtomicUsize, Ordering};

    static NEXT: AtomicUsize = AtomicUsize::new(0);
    let id = NEXT.fetch_add(1, Ordering::Relaxed);
    Path::new(env!("CARGO_TARGET_TMPDIR"))
        .join(format!("atlas-{hash}-{form:?}-{}-{id}.i", std::process::id()))
}

#[test]
fn same_shader_and_form_get_distinct_output_paths() {
    let path = || expanded_path(PROGRAMS[3], Form::Lamp);
    assert_ne!(path(), path());
}

/// Program `hash` in `form`, as the compiler's preprocessor leaves it (comments gone, macros and
/// conditionals resolved), with the flags the build compiles it with.
pub fn expanded(dxc: &Path, hash: &str, form: Form) -> String {
    let from = replace_dir().join(format!("{hash}.compute.hlsl"));
    let to = expanded_path(hash, form);
    let run = Command::new(dxc)
        .args([
            "-nologo",
            "-T",
            "cs_6_6",
            "-E",
            "main",
            "-HV",
            "2021",
            "-enable-16bit-types",
        ])
        .arg("-DLARP_VIEW_HEAP_SIZE=1000000u")
        .args(form.defines())
        .arg("-P")
        .arg("-Fi")
        .arg(&to)
        .arg(&from)
        .output()
        .unwrap_or_else(|e| panic!("dxc ({}) did not start: {e}", dxc.display()));
    assert!(
        run.status.success(),
        "{hash} {form:?}: dxc -P failed:\n{}",
        String::from_utf8_lossy(&run.stderr)
    );
    let text = std::fs::read_to_string(&to).unwrap_or_else(|e| panic!("{}: {e}", to.display()));
    let _ = std::fs::remove_file(&to);
    text
}

/// The code lines of a preprocessed program (no line markers, no blank lines, trimmed).
pub fn code(text: &str) -> Vec<&str> {
    text.lines()
        .map(str::trim)
        .filter(|l| !l.is_empty() && !l.starts_with('#') && !l.starts_with("//"))
        .collect()
}

/// Whether `line` is `precise float _a = _b * _b;` once the parentheses the macros leave are gone:
/// a value times itself.
pub fn squares(line: &str) -> bool {
    let statement: String = line
        .split("//")
        .next()
        .unwrap_or(line)
        .chars()
        .filter(|c| !matches!(c, '(' | ')'))
        .collect();
    let Some(rest) = statement.trim().strip_prefix("precise float _") else {
        return false;
    };
    let Some((_, product)) = rest.split_once(" = ") else {
        return false;
    };
    let Some((a, b)) = product.strip_suffix(';').and_then(|p| p.split_once(" * ")) else {
        return false;
    };
    a == b && a.starts_with('_')
}

/// The predicates of a source's statements `uint4 _a = WaveActiveBallot(_p);`, in its order.
pub fn balloted(source: &str) -> Vec<&str> {
    source
        .lines()
        .filter_map(|line| {
            let rest = line.trim_start().strip_prefix("uint4 _")?;
            let (_, call) = rest.split_once(" = WaveActiveBallot(")?;
            let predicate = call.trim_end().strip_suffix(");")?;
            let digits = predicate.strip_prefix('_')?;
            (!digits.is_empty() && digits.bytes().all(|b| b.is_ascii_digit())).then_some(predicate)
        })
        .collect()
}

/// Each program's reads and stores of the atlas (the denoisers' reads are their nine lanes').
pub const ACCESSES: [(&str, usize, usize); 7] = [
    ("96ccb14ef981fd85", 8, 4),
    ("0e64f14fae060d04", 4, 4),
    ("002e93a6cc2aa355", 2, 2),
    ("07c93bfb77fecebb", 1, 1),
    ("dbdbf36298727135", 2, 2),
    ("b1eb5db361c10621", 9, 2),
    ("c07823591d4c66c0", 9, 2),
];
