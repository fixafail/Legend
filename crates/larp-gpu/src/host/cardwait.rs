// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Bounded-slice GPU fence waits so device removal never deadlocks indefinitely.
//!
//! Normal waits complete on the first `WaitForSingleObject(event, 1000)` call
//! with zero extra syscalls. If a wait exceeds 1 s, each slice polls
//! `ID3D12Device::GetDeviceRemovedReason` so a TDR / removed device (including
//! under vkd3d-proton `VKD3D_CONFIG=fault`/`breadcrumbs`, where removed devices
//! leave fences unsignalled) terminates cleanly with a diagnostic report in both
//! release and diagnostics builds. A still-alive slow wait reports once after
//! `slow_after` without killing the process.

use std::time::{Duration, Instant};

use windows::Win32::Foundation::{HANDLE, WAIT_EVENT, WAIT_OBJECT_0, WAIT_TIMEOUT};
use windows::Win32::System::Threading::WaitForSingleObject;

const SLICE_MS: u32 = 1000;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Outcome {
    Signaled,
    DeviceRemoved,
    WaitFailed(u32),
}

/// Core polling loop parameterized over wait, removal check, clock, and slow
/// callback for deterministic unit testing.
fn wait_with(
    slow_after: Duration,
    mut wait_slice: impl FnMut(u32) -> WAIT_EVENT,
    mut device_removed: impl FnMut() -> bool,
    mut elapsed: impl FnMut() -> Duration,
    mut on_slow: impl FnMut(),
) -> (Outcome, bool) {
    let mut reported_slow = false;
    loop {
        let result = wait_slice(SLICE_MS);
        if result == WAIT_OBJECT_0 {
            return (Outcome::Signaled, reported_slow);
        }
        if result != WAIT_TIMEOUT {
            return (Outcome::WaitFailed(result.0), reported_slow);
        }
        if device_removed() {
            return (Outcome::DeviceRemoved, reported_slow);
        }
        if !reported_slow && elapsed() >= slow_after {
            reported_slow = true;
            on_slow();
        }
    }
}

/// Waits for `event` in 1-second slices, polling `GetDeviceRemovedReason()` on
/// timeout so a removed GPU fails cleanly instead of hanging indefinitely.
/// Fires `on_slow` at most once if the wait stays alive past `slow_after`.
pub(super) fn wait(event: HANDLE, what: &str, slow_after: Duration, mut on_slow: impl FnMut()) {
    let started = Instant::now();
    let (outcome, reported_slow) = wait_with(
        slow_after,
        |slice_ms| {
            // SAFETY: the caller owns this event handle for the duration of the wait.
            unsafe { WaitForSingleObject(event, slice_ms) }
        },
        || {
            // SAFETY: a plain query on the live host device.
            super::host().is_some_and(|host| unsafe { host.device.GetDeviceRemovedReason() }.is_err())
        },
        || started.elapsed(),
        &mut on_slow,
    );
    match outcome {
        Outcome::Signaled => {
            if reported_slow {
                tracing::warn!(what, ms = started.elapsed().as_millis() as u64, "card wait: ended after all");
            }
        }
        Outcome::DeviceRemoved => {
            super::fail(format_args!("host GPU device removed while waiting for {what}"));
        }
        Outcome::WaitFailed(code) => {
            super::fail(format_args!("card wait for {what} failed ({code:#x})"));
        }
    }
}

#[cfg(test)]
mod tests {
    use windows::Win32::Foundation::WAIT_FAILED;

    use super::*;

    #[test]
    fn fast_signal_never_polls_device_or_reports_slow() {
        let mut slices = Vec::new();
        let mut polls = 0usize;
        let mut slow_calls = 0usize;
        let (outcome, reported) = wait_with(
            Duration::from_secs(5),
            |ms| {
                slices.push(ms);
                WAIT_OBJECT_0
            },
            || {
                polls += 1;
                false
            },
            || Duration::ZERO,
            || slow_calls += 1,
        );
        assert_eq!(outcome, Outcome::Signaled);
        assert!(!reported);
        assert_eq!(slices, [SLICE_MS]);
        assert_eq!(polls, 0);
        assert_eq!(slow_calls, 0);
    }

    #[test]
    fn slow_wait_fires_on_slow_once_and_returns_signaled() {
        let step = std::cell::Cell::new(0u64);
        let mut polls = 0usize;
        let mut slow_at = Vec::new();
        let (outcome, reported) = wait_with(
            Duration::from_secs(5),
            |ms| {
                assert_eq!(ms, SLICE_MS);
                let next = step.get() + 1;
                step.set(next);
                if next <= 7 { WAIT_TIMEOUT } else { WAIT_OBJECT_0 }
            },
            || {
                polls += 1;
                false
            },
            || Duration::from_secs(step.get()),
            || slow_at.push(step.get()),
        );
        assert_eq!(outcome, Outcome::Signaled);
        assert!(reported);
        assert_eq!(polls, 7);
        assert_eq!(slow_at, [5], "on_slow must fire exactly once upon reaching slow_after");
    }

    #[test]
    fn device_removal_aborts_immediately_on_first_timeout_slice() {
        let step = std::cell::Cell::new(0u64);
        let mut slow_calls = 0usize;
        let (outcome, reported) = wait_with(
            Duration::from_secs(10),
            |_| {
                step.set(step.get() + 1);
                WAIT_TIMEOUT
            },
            || true,
            || Duration::from_secs(step.get()),
            || slow_calls += 1,
        );
        assert_eq!(outcome, Outcome::DeviceRemoved);
        assert!(!reported);
        assert_eq!(step.get(), 1, "device removal must terminate on the very first 1 s slice");
        assert_eq!(slow_calls, 0);
    }

    #[test]
    fn unexpected_wait_error_fails_closed() {
        let mut polls = 0usize;
        let (outcome, reported) = wait_with(
            Duration::from_secs(5),
            |_| WAIT_FAILED,
            || {
                polls += 1;
                false
            },
            || Duration::ZERO,
            || panic!("on_slow must not run on wait failure"),
        );
        assert_eq!(outcome, Outcome::WaitFailed(WAIT_FAILED.0));
        assert!(!reported);
        assert_eq!(polls, 0);
    }
}
