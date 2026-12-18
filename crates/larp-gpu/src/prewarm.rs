// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Offline shader cache pre-warming using the exact host GPU device capabilities
//! and content-addressed disk cache (`LARP_CACHE_DIR/shaders`) used at runtime.
//!
//! Lives in its own module so `shader_cache.rs` (which hashes its own source into
//! the shader cache build key) stays completely untouched (`Cache: NONE`).

use std::path::PathBuf;

/// Initializes the host D3D12 device (populating wave size, NVIDIA vendor flag,
/// and view-heap limits so cache keys match `run` bit-for-bit) and opens the
/// disk shader cache at `shaders_dir`.
pub fn init_host_and_cache(shaders_dir: PathBuf) -> Result<(), String> {
    if crate::host::host().is_none() {
        return Err(
            "no compatible D3D12 host device (Enhanced Barriers required — place D3D12\\D3D12Core.dll beside executable on Windows 10)".to_owned(),
        );
    }
    crate::shader_cache::use_shader_cache(shaders_dir);
    Ok(())
}

/// Translates one console shader container into the disk shader cache (or returns
/// immediately on cache hit) using the exact runtime key and encoder.
pub fn translate_to_cache(container: &[u8]) -> Result<(), String> {
    crate::shader_cache::host_shader(container).map(|_| ())
}

/// Returns `(cache_hits, cache_misses)` recorded during this prewarm session.
pub fn counts() -> (u64, u64) {
    crate::shader_cache::counts()
}
