// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! A zero-filled span in a new snapshot still has to overwrite the previous
//! contents on the card. Only change the source of that copy, never its target.

use super::{Host, Pool, host_if_initialized, on_wine};
use crate::changed::Parts;
use std::sync::{
    Mutex,
    atomic::{AtomicBool, Ordering},
};
use windows::Win32::Graphics::Direct3D12::{ID3D12GraphicsCommandList, ID3D12Resource};

const BLOCK: usize = 64 << 10;
const LOCAL: usize = 1 << 20;
const LIMIT: usize = 16 << 20;

pub(super) struct Seed {
    enabled: AtomicBool,
    before: u64,
    local: ID3D12Resource,
    _upload: ID3D12Resource,
    scratch: Mutex<Vec<u8>>,
}

impl Seed {
    /// Called under the submission lock on the first non-empty Copy list.
    /// The source is not published to producers until copy_sent advances.
    pub(super) fn record(host: &Host, list: &ID3D12GraphicsCommandList) -> Option<Self> {
        if on_wine()
            || !host.is_discrete_nvidia()
            || host.adapter_memory() <= 12 << 30
            || !crate::perf_flags::opt_copy_batch()
        {
            return None;
        }
        let local = host.default_read_buffer(Pool::Copies, LOCAL as u64)?;
        let (upload, ptr) = host.upload_buffer(Pool::Copies, BLOCK as u64)?;
        // SAFETY: mapped private upload and disjoint, in-bounds writes to the
        // new local buffer. Both are retained by the host. The next use is on
        // the same queue in a later ExecuteCommandLists, after decay to COMMON.
        unsafe {
            ptr.write_bytes(0, BLOCK);
            for offset in (0..LOCAL).step_by(BLOCK) {
                list.CopyBufferRegion(&local, offset as u64, &upload, 0, BLOCK as u64);
            }
        }
        Some(Self {
            enabled: AtomicBool::new(false),
            before: host.copy_sent.load(Ordering::Acquire),
            local,
            _upload: upload,
            scratch: Mutex::new(Vec::new()),
        })
    }
}

/// One bit per part, in destination order. A set bit always addresses
/// [0, len) of the immutable local buffer instead of the upload arena.
pub(crate) struct Selection {
    local: &'static ID3D12Resource,
    mask: u64,
}

pub(crate) fn sources<'a>(
    upload: &'a ID3D12Resource,
    offset: u64,
    parts: &'a Parts,
    zeros: Option<&'a Selection>,
) -> impl Iterator<Item = (&'a ID3D12Resource, u64, u64, u64)> {
    parts.iter().enumerate().map(move |(i, &(at, len))| {
        if let Some(z) = zeros
            && (z.mask >> i) & 1 != 0
        {
            (z.local, 0, at, len)
        } else {
            (upload, offset + at, at, len)
        }
    })
}

/// Scan only the private snapshot, never the write-combined upload memory.
/// Keep a hard cap on list expansion. On overflow supply the original whole
/// snapshot. No previous-frame state or comparison with the destination.
fn stage(snapshot: &[u8], upload: &mut [u8], parts: &mut Parts) -> u64 {
    debug_assert_eq!(snapshot.len(), upload.len());
    static ZERO: [u8; BLOCK] = [0; BLOCK];
    parts.clear();
    let mut mask = 0u64;
    let mut prev = false;
    for (i, chunk) in snapshot.chunks(BLOCK).enumerate() {
        let start = i * BLOCK;
        let zero = chunk == &ZERO[..chunk.len()];
        if zero == prev
            && let Some((_, len)) = parts.last_mut()
            && (!zero || *len < LOCAL as u64)
        {
            *len += chunk.len() as u64;
        } else {
            if parts.len() == u64::BITS as usize {
                upload.copy_from_slice(snapshot);
                parts.clear();
                parts.push((0, snapshot.len() as u64));
                return 0;
            }
            mask |= (zero as u64) << parts.len();
            parts.push((start as u64, chunk.len() as u64));
            prev = zero;
        }
    }
    for (i, &(at, len)) in parts.iter().enumerate() {
        if mask & (1 << i) == 0 {
            let span = at as usize..(at + len) as usize;
            upload[span.clone()].copy_from_slice(&snapshot[span]);
        }
    }
    mask
}

/// Queue activity is a cost hint, never a synchronization condition.
/// Do not tax CPU-bound frames with a snapshot scan. Decide once per
/// existing reporting window, using the unrounded time-weighted fraction.
fn saturated(busy: Option<f64>, covered: f64, elapsed: f64) -> bool {
    elapsed > 0.0
        && elapsed.is_finite()
        && covered == elapsed
        && busy.is_some_and(|pct| (97.0..=100.0).contains(&pct))
}

pub(super) fn select(busy: Option<f64>, covered: f64, elapsed: f64) {
    let Some(seed) = host_if_initialized()
        .and_then(|h| h.copy_zero.get())
        .and_then(Option::as_ref)
    else {
        return;
    };
    let enabled = saturated(busy, covered, elapsed);
    seed.enabled.store(enabled, Ordering::Relaxed);
    if crate::cardzones::times() {
        tracing::info!(
            enabled,
            busy,
            covered,
            elapsed,
            "copy source: scan Taken snapshots"
        );
    }
}

fn available() -> Option<&'static Seed> {
    let host = host_if_initialized()?;
    let seed = host.copy_zero.get()?.as_ref()?;
    // A geometry unmap can advance this fence before the first upload list.
    (seed.enabled.load(Ordering::Relaxed) && host.copy_sent.load(Ordering::Acquire) > seed.before)
        .then_some(seed)
}

/// The caller has already excluded anything with readback or a persistent
/// changed-page record. Use at most one scratch per device. A busy scratch
/// simply uses the original direct read. Read the title exactly once.
pub(crate) fn take(src: *const u8, upload: &mut [u8], parts: &mut Parts) -> Option<Selection> {
    let len = upload.len();
    debug_assert_eq!(parts.as_slice(), &[(0, len as u64)]);
    if (BLOCK..=LIMIT).contains(&len)
        && let Some(seed) = available()
        && let Ok(mut buf) = seed.scratch.try_lock()
    {
        let extra = len.saturating_sub(buf.len());
        if extra == 0 || buf.try_reserve_exact(extra).is_ok() {
            if extra != 0 {
                buf.resize(len, 0);
            }
            let bytes = &mut buf[..len];
            if !super::read_title(src, bytes) {
                upload.fill(0);
                return None;
            }
            let mask = stage(bytes, upload, parts);
            return (mask != 0).then_some(Selection {
                local: &seed.local,
                mask,
            });
        }
    }
    if !super::read_title(src, upload) {
        upload.fill(0);
    }
    None
}

#[cfg(test)]
mod tests {
    use super::super::{CopyClass, CopyRef, host};
    use super::*;
    use std::time::{Duration, Instant};

    fn check(bytes: &[u8], expected_count: usize) -> u64 {
        let mut upload = vec![0x5a; bytes.len()];
        let mut parts = Vec::new();
        let mask = stage(bytes, &mut upload, &mut parts);
        assert_eq!(parts.len(), expected_count);
        let mut end = 0;
        for (i, &(at, len)) in parts.iter().enumerate() {
            assert_eq!(at, end);
            assert!(len > 0);
            end += len;
            let r = at as usize..end as usize;
            if (mask >> i) & 1 != 0 {
                assert!(len <= LOCAL as u64);
                assert!(bytes[r.clone()].iter().all(|&b| b == 0));
                assert!(upload[r].iter().all(|&b| b == 0x5a));
            } else {
                assert_eq!(bytes[r.clone()], upload[r]);
            }
        }
        assert_eq!(end as usize, bytes.len());
        mask
    }

    #[test]
    fn only_a_fully_observed_gpu_bound_window_pays_for_scanning() {
        for busy in [None, Some(f64::NAN), Some(-1.0), Some(96.999), Some(101.0)] {
            assert!(!saturated(busy, 5.0, 5.0));
        }
        for pct in [97.0, 99.3, 100.0] {
            assert!(saturated(Some(pct), 5.08, 5.08));
            assert!(!saturated(Some(pct), 4.2, 5.08));
            assert!(!saturated(Some(pct), 0.0, 0.0));
        }
    }

    #[test]
    fn exact_bytes_and_local_bounds() {
        let mut image = vec![0; 2 * LOCAL + 19];
        assert_eq!(check(&image, 3), 7);
        image[BLOCK - 1] = 0x80; // keep the sign bit of -0.0
        image[BLOCK] = 1;
        image[2 * LOCAL + 18] = 1;
        assert_eq!(check(&image, 4), 6);
        image.fill(1);
        assert_eq!(check(&image, 1), 0);
    }

    #[test]
    fn one_copy_if_too_fragmented() {
        let mut image = vec![0; 65 * BLOCK];
        for i in (0..65).step_by(2) {
            image[i * BLOCK] = 1;
        }
        assert_eq!(check(&image[..64 * BLOCK], 64), 0xaaaa_aaaa_aaaa_aaaa);
        assert_eq!(check(&image, 1), 0);
    }

    #[test]
    #[ignore = "isolated discrete NVIDIA >12 GiB with the D3D12 debug layer"]
    fn taken_local_zero_readback() {
        let h = host().unwrap();
        assert!(h.messages.is_some());
        let _lock = h.submitted.lock().unwrap();
        const N: usize = 2 * LOCAL + 5 * BLOCK + 19;
        const OFF: usize = 513;
        let (input, ptr) = h.upload_buffer(Pool::Copies, (N + OFF) as u64).unwrap();
        let (poison, full) = h.upload_buffer(Pool::Copies, N as u64).unwrap();
        let out = h.read_back_buffer(Pool::ReadBack, N as u64).unwrap();
        // SAFETY: private mapped buffers, retained until the final fence.
        let staged = unsafe {
            full.write_bytes(0xad, N);
            ptr.write_bytes(0xcc, OFF + N);
            std::slice::from_raw_parts_mut(ptr.add(OFF), N)
        };
        let fill = |at, len| CopyRef {
            class: CopyClass::Taken,
            from: &poison,
            to: &out,
            offset: 0,
            at,
            len,
        };
        h.copy_send_refs(1, &[fill(0, N as u64)]);
        assert!(available().is_none());
        select(Some(99.0), 5.0, 5.0);
        assert!(available().is_none());
        h.signal_copies();
        assert!(available().is_some());
        select(Some(92.0), 5.0, 5.0);
        let mut parts = vec![(0, N as u64)];
        let inactive = vec![0u8; N];
        let mut direct = vec![0xaau8; N];
        assert!(take(inactive.as_ptr(), &mut direct, &mut parts).is_none());
        assert_eq!(inactive, direct);
        assert_eq!(parts, [(0, N as u64)]);
        select(Some(98.0), 5.0, 5.0);
        assert!(take(std::ptr::null(), staged, &mut parts).is_none());
        assert_eq!(parts, [(0, N as u64)]);
        let mut expected = vec![0u8; N];
        expected[BLOCK - 1] = 0x80;
        expected[2 * LOCAL + BLOCK + 1] = 0xff;
        expected[N - 1] = 0x82;
        let selection = take(expected.as_ptr(), staged, &mut parts).unwrap();
        assert_ne!(selection.mask, 0);
        // A later window cannot change the contents of a pending send.
        select(None, 0.0, 5.0);
        assert!(available().is_none());
        let mut copies: Vec<_> = sources(&input, OFF as u64, &parts, Some(&selection))
            .map(|(from, offset, at, len)| CopyRef {
                class: CopyClass::Taken,
                from,
                to: &out,
                offset,
                at,
                len,
            })
            .collect();
        for at in [BLOCK - 8, 3 * BLOCK + 57, 2 * LOCAL + BLOCK + 113] {
            copies.push(fill(at as u64, 64));
            expected[at..at + 64].fill(0xad);
        }
        h.copy_send_refs(2, &copies);
        h.signal_copies();
        let value = h.copy_sent.load(Ordering::Acquire);
        let start = Instant::now();
        // SAFETY: the two submissions have completed before accessing the
        // readback allocation, and we never access the mapping after Unmap.
        unsafe {
            while h.copy_fence.GetCompletedValue() < value {
                assert!(start.elapsed() < Duration::from_secs(10));
                std::thread::yield_now();
            }
            assert_ne!(h.copy_fence.GetCompletedValue(), u64::MAX);
            let mut raw = std::ptr::null_mut();
            out.Map(0, None, Some(&mut raw)).unwrap();
            let found = std::slice::from_raw_parts(raw.cast::<u8>(), N);
            let errors = found.iter().zip(&expected).filter(|(a, b)| a != b).count();
            out.Unmap(0, Some(&Default::default()));
            eprintln!(
                "bytes={N} mismatches={errors} pieces={} mask={:#x} fence={value}",
                parts.len(),
                selection.mask
            );
            assert_eq!(errors, 0);
        }
        assert_eq!(h.log_messages(), None);
    }
}
