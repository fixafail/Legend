// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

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

    if std::env::var("CARGO_CFG_TARGET_ENV").as_deref() == Ok("msvc") {
        // Same Agility SDK data exports and delay-loads as `apps/larp/build.rs`.
        println!("cargo:rustc-link-arg-bins=/EXPORT:D3D12SDKVersion,DATA");
        println!("cargo:rustc-link-arg-bins=/EXPORT:D3D12SDKPath,DATA");
        println!("cargo:rustc-link-arg-bins=/DELAYLOAD:winmm.dll");
        println!("cargo:rustc-link-arg-bins=/DELAYLOAD:d3d12.dll");
        // Guarantee `opengl32.dll` is NEVER loaded when `Legend.exe` runs in engine mode (`run`).
        println!("cargo:rustc-link-arg-bins=/DELAYLOAD:opengl32.dll");
        println!("cargo:rustc-link-arg-bins=delayimp.lib");
    }
}
