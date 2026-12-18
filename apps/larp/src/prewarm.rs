// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Pre-translates console shader containers into the real runtime disk cache
//! (`LARP_CACHE_DIR/shaders`) with live stdout progress for the C64 prestart intro.
//!
//! Strictly read-only on the game directory.

use std::collections::HashSet;
use std::io::Write as _;
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::time::{Duration, Instant};

use anyhow::{Context, Result, bail};
use larp_shader::{Container, FourCC, native_programs};

use crate::shader::{MAX_FILE, sources};

/// Locates shader archive files under `path` without reading unrelated multi-GB archives.
fn discover_shader_archives(path: &Path) -> Result<Vec<PathBuf>> {
    if path.is_file() {
        return Ok(vec![path.to_path_buf()]);
    }
    if !path.is_dir() {
        bail!("prewarm path does not exist: {}", path.display());
    }

    let mut archives = Vec::new();
    for entry in std::fs::read_dir(path)
        .with_context(|| format!("reading game directory {}", path.display()))?
        .flatten()
    {
        let p = entry.path();
        if !p.is_file() {
            continue;
        }
        let Some(name) = p.file_name().and_then(|n| n.to_str()) else {
            continue;
        };
        let low = name.to_ascii_lowercase();
        if low.contains("shader") && (low.ends_with(".rpf") || low.ends_with(".sgd5")) {
            archives.push(p);
        }
    }
    archives.sort();
    Ok(archives)
}

fn flush_line(line: &str) {
    println!("{line}");
    let _ = std::io::stdout().flush();
}

// The launcher consumes stdout as a protocol, but retains only stderr
// in prewarm.log. Keep a summary there even for an empty scan.
fn completed_scan(total: usize, hits: u64, misses: u64, elapsed_ms: u128) {
    tracing::info!(total, hits, misses, elapsed_ms, "shader prewarm complete");
    flush_line(&format!("PREWARM_DONE {total} {total} {hits} {misses} {elapsed_ms}"));
}

// Match larp-gpu's pipeline::make::memory_cap, including its unknown-RAM fallback.
// The largest containers run first, so their peak working sets can coincide.
fn memory_cap(ram_gib: Option<u64>) -> usize {
    match ram_gib {
        Some(0..=16) => 4,
        Some(17..=24) => 6,
        Some(25..=32) => 12,
        Some(33..=64) => 16,
        Some(_) => 24,
        None => 8,
    }
}

fn worker_count(logical: usize, ram_bytes: u64, jobs: Option<usize>) -> usize {
    // Leave the C64 intro and desktop two threads on larger CPUs.
    let cpu = if logical > 4 { logical - 2 } else { logical };
    let ram_gib = (ram_bytes != 0).then_some(ram_bytes >> 30);
    jobs.unwrap_or_else(|| cpu.min(memory_cap(ram_gib))).max(1)
}

pub fn run(path: PathBuf, jobs: Option<usize>) -> Result<()> {
    let started = Instant::now();
    let cfg = larp_core::Config::load()?;
    let shaders_dir = cfg.cache_subdir("shaders")?;

    flush_line("PREWARM_INIT");
    larp_gpu::prewarm::init_host_and_cache(shaders_dir).map_err(anyhow::Error::msg)?;
    let _ = larp_hle::modules::d3d12x::shader_replace::open();

    let archives = discover_shader_archives(&path)?;
    if archives.is_empty() {
        completed_scan(0, 0, 0, 0);
        return Ok(());
    }

    let logical = std::thread::available_parallelism().map_or(4, |n| n.get());
    let threads = worker_count(logical, larp_hle::modules::audio::total_system_ram_bytes(), jobs);

    let mut unique_containers: Vec<Vec<u8>> = Vec::new();
    let mut seen: HashSet<[u8; 32]> = HashSet::new();

    for archive in &archives {
        let len = std::fs::metadata(archive).map_or(0, |m| m.len());
        if len == 0 || len > MAX_FILE {
            continue;
        }
        let data = std::fs::read(archive)
            .with_context(|| format!("reading shader archive {}", archive.display()))?;
        for src in sources(&data) {
            let Some(bytes) = src.bytes() else {
                continue;
            };
            let Ok(parsed) = Container::parse(&bytes) else {
                continue;
            };
            let has_native = parsed
                .part(FourCC::DXIL)
                .and_then(|dxil| native_programs(dxil.data).ok())
                .is_some_and(|p| !p.is_empty());
            if !has_native {
                continue;
            }
            let key = *blake3::hash(&bytes).as_bytes();
            if seen.insert(key) {
                unique_containers.push(bytes.into_owned());
            }
        }
    }

    let total = unique_containers.len();
    flush_line(&format!("PREWARM_SCAN {total}"));
    if total == 0 {
        completed_scan(0, 0, 0, 0);
        return Ok(());
    }

    // Schedule largest shader containers first (LPT) to avoid long single-thread
    // tail stragglers and pair with byte-weighted progress so the C64 copperbar
    // advances smoothly from second 1 (zero ETA).
    unique_containers.sort_unstable_by(|a, b| b.len().cmp(&a.len()));
    let total_weight: u64 = unique_containers
        .iter()
        .map(|b| (b.len() as u64).max(1))
        .sum::<u64>()
        .max(1);

    let next = AtomicUsize::new(0);
    let completed = AtomicUsize::new(0);
    let done_weight = AtomicU64::new(0);
    let report_lock = Mutex::new((0usize, Instant::now()));

    std::thread::scope(|scope| -> Result<()> {
        for _ in 0..threads.min(total) {
            // Reserve enough stack for deeply nested translations, including with --jobs.
            let builder = std::thread::Builder::new().stack_size(8 << 20);
            builder.spawn_scoped(scope, || {
                while let Some(bytes) = unique_containers.get(next.fetch_add(1, Ordering::Relaxed)) {
                    let _ = larp_gpu::prewarm::translate_to_cache(bytes);
                    let w = (bytes.len() as u64).max(1);
                    let cur_w = done_weight.fetch_add(w, Ordering::Relaxed) + w;
                    let done = completed.fetch_add(1, Ordering::Relaxed) + 1;
                    let periodic = (done & 15) == 0 || done == total;
                    if let Ok(mut state) = report_lock.try_lock()
                        && done > state.0
                        && (periodic || state.1.elapsed() >= Duration::from_millis(200))
                    {
                        state.0 = done;
                        state.1 = Instant::now();
                        let (hits, misses) = larp_gpu::prewarm::counts();
                        let permille = if done >= total {
                            1000
                        } else {
                            ((cur_w.saturating_mul(1000)) / total_weight).clamp(1, 999)
                        };
                        flush_line(&format!("PREWARM {done} {total} {hits} {misses} {permille}"));
                    }
                }
            }).context("starting shader prewarm worker")?;
        }
        Ok(())
    })?;

    let (hits, misses) = larp_gpu::prewarm::counts();
    let elapsed_ms = started.elapsed().as_millis();
    // Write build-scoped completion stamp so the launcher knows this exact build's
    // shader prewarm finished and subsequent launches skip straight into the game (0 ms).
    if let Ok(shaders_dir) = cfg.cache_subdir("shaders") {
        let stamp_path = shaders_dir.join(".legend-prewarm.stamp");
        let _ = std::fs::write(
            &stamp_path,
            format!("commit={}\ntotal={total}\n", crate::COMMIT_BUILT),
        );
    }
    completed_scan(total, hits, misses, elapsed_ms);
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::worker_count;

    #[test]
    fn prewarm_defaults_respect_physical_ram_and_cpu_limits() {
        for (gib, expected) in [(0, 8), (16, 4), (17, 6), (24, 6), (25, 12), (32, 12), (33, 16), (64, 16), (65, 24)] {
            assert_eq!(worker_count(64, gib << 30, None), expected, "{gib} GiB");
        }
        assert_eq!(worker_count(12, (16 << 30) - 1, None), 4);
        assert_eq!(worker_count(12, 32 << 30, None), 10);
        assert_eq!(worker_count(4, 16 << 30, None), 4);
        assert_eq!(worker_count(1, 16 << 30, None), 1);
    }

    #[test]
    fn prewarm_explicit_jobs_override_both_limits() {
        assert_eq!(worker_count(8, 16 << 30, Some(11)), 11);
        assert_eq!(worker_count(64, 64 << 30, Some(1)), 1);
    }
}
