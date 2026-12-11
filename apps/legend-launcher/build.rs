use std::process::Command;

fn main() {
    println!("cargo:rerun-if-changed=build.rs");
    println!("cargo:rerun-if-env-changed=LEGEND_GIT_SHA");

    let git = |args: &[&str]| -> Option<String> {
        let out = Command::new("git").args(args).output().ok()?;
        let text = String::from_utf8(out.stdout).ok()?;
        (out.status.success() && !text.trim().is_empty()).then(|| text.trim().to_owned())
    };

    for git_file in ["HEAD", "logs/HEAD"] {
        if let Some(path) = git(&["rev-parse", "--git-path", git_file]) {
            println!("cargo:rerun-if-changed={path}");
        }
    }

    let sha = std::env::var("LEGEND_GIT_SHA")
        .ok()
        .filter(|s| !s.trim().is_empty())
        .or_else(|| git(&["rev-parse", "--short=7", "HEAD"]))
        .unwrap_or_else(|| "unknown".to_owned());

    let clean_sha: String = sha
        .trim()
        .chars()
        .filter(|c| c.is_ascii_alphanumeric() || matches!(c, '-' | '.'))
        .take(16)
        .collect();

    let clean_sha = if clean_sha.is_empty() {
        "unknown".to_owned()
    } else {
        clean_sha
    };

    let version = std::env::var("CARGO_PKG_VERSION").unwrap_or_else(|_| "0.1.0".to_owned());
    println!("cargo:rustc-env=LEGEND_GIT_SHA={clean_sha}");
    println!("cargo:rustc-env=LEGEND_VERSION={version}");
}
