// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Delay-loads `d3d12.dll` for `larp-shader` test binaries on Windows MSVC
//! so `emit::host` can choose between a staged Agility SDK runtime
//! (`D3D12\D3D12Core.dll` beside the test binary) and Windows' own runtime
//! before Direct3D 12 is initialized.

fn main() {
    println!("cargo:rerun-if-changed=build.rs");
    if std::env::var("CARGO_CFG_TARGET_ENV").as_deref() == Ok("msvc") {
        // Note: `rustc-link-arg-tests` only applies to integration tests (`tests/*.rs`),
        // not library unit tests (`--lib`). `rustc-link-arg` applies to all linked
        // targets of this crate (including `--lib` unit tests) and does not affect
        // rlib consumers.
        println!("cargo:rustc-link-arg=/DELAYLOAD:d3d12.dll");
        println!("cargo:rustc-link-arg=delayimp.lib");
        // Integration tests that do not import d3d12.dll emit benign LNK4199.
        println!("cargo:rustc-link-arg=/IGNORE:4199");
    }
}
