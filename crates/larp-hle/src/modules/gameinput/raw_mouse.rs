// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

//! Dedicated real-time Raw Input mouse thread (`HWND_MESSAGE` + `RIDEV_INPUTSINK`).
//!
//! Root cause addressed:
//! When `RegisterRawInputDevices` targets the title's own top-level HWND, Windows
//! only delivers `WM_INPUT` packets when the title thread pumps `PeekMessage` once
//! per frame (every ~16–33 ms). At 30–60 FPS with a 1000+ Hz gaming mouse this
//! creates two defects:
//! 1. Beat-frequency camera stutter (frames alternating between 0 ms and 45 ms of
//!    accumulated mouse counts depending on pump timing relative to `look_pull`).
//! 2. Up to one full frame of unnecessary mouse input latency while packets sit
//!    queued in the title's UI message queue.
//!
//! By registering `HID_USAGE_GENERIC_MOUSE` on a dedicated, high-priority
//! `HWND_MESSAGE` thread (`RIDEV_INPUTSINK`, without `RIDEV_NOLEGACY` so normal
//! clicks/wheel/map/F10 window messages on the game window are untouched), mouse
//! deltas accumulate lock-free within microseconds of the USB HID report, while
//! strict capture + foreground + menu + map guards prevent background leakage.
//!
//! Opt out with `LARP_MOUSE_RAW_THREAD=0` (or `off`/`false`/`no`), which falls
//! back automatically to the game window's `WM_INPUT` path.

use std::sync::atomic::{AtomicBool, Ordering};
#[cfg(all(windows, not(test)))]
use std::sync::OnceLock;

/// Parses `LARP_MOUSE_RAW_THREAD` (defaults to `true`).
pub(super) fn parse_raw_thread_enabled(value: Option<&str>) -> bool {
    match value.map(|v| v.trim().to_ascii_lowercase()) {
        None => true,
        Some(v) if v.is_empty() => true,
        Some(v) => !matches!(v.as_str(), "0" | "off" | "false" | "no"),
    }
}

/// Pure gate deciding whether a `RIDEV_INPUTSINK` mouse delta should be
/// ingested by the game right now.
///
/// Requires active mouse capture on a non-null window, neither F10 menu nor
/// world map open, and the foreground window matching either the capture HWND
/// itself or its root owner (prevents stale deltas leaking across Alt-Tab
/// before the title thread processes `WM_KILLFOCUS`).
pub(super) fn should_ingest_sink_delta(
    captured: bool,
    capture_hwnd: usize,
    fg_hwnd: usize,
    capture_root_hwnd: usize,
    menu_open: bool,
    map_open: bool,
) -> bool {
    if !captured || capture_hwnd == 0 || menu_open || map_open {
        return false;
    }
    fg_hwnd != 0 && (fg_hwnd == capture_hwnd || fg_hwnd == capture_root_hwnd)
}

static ACTIVE: AtomicBool = AtomicBool::new(false);

/// True once the dedicated `HWND_MESSAGE` Raw Input thread is running and owns
/// the process-wide `HID_USAGE_GENERIC_MOUSE` registration.
pub(super) fn is_active() -> bool {
    ACTIVE.load(Ordering::Acquire)
}

#[cfg(all(windows, not(test)))]
fn wanted() -> bool {
    static WANTED: OnceLock<bool> = OnceLock::new();
    *WANTED.get_or_init(|| {
        parse_raw_thread_enabled(std::env::var("LARP_MOUSE_RAW_THREAD").ok().as_deref())
    })
}

/// Starts the dedicated Raw Input mouse thread once and waits until its
/// `HWND_MESSAGE` sink and `RIDEV_INPUTSINK` registration succeed or fail.
///
/// Returns `true` when the dedicated thread owns Raw Mouse Input, or `false`
/// when opted out or unavailable (caller falls back to registering on the game
/// window directly).
#[cfg(all(windows, not(test)))]
pub(super) fn ensure_started() -> bool {
    if !wanted() {
        return false;
    }
    static STARTED: OnceLock<bool> = OnceLock::new();
    *STARTED.get_or_init(spawn_sink_thread)
}

#[cfg(all(windows, not(test)))]
fn spawn_sink_thread() -> bool {
    let (tx, rx) = std::sync::mpsc::sync_channel::<Result<usize, String>>(1);
    let spawned = std::thread::Builder::new()
        .name("legend-raw-mouse".into())
        .spawn(move || sink_thread_main(tx));
    if let Err(err) = spawned {
        tracing::warn!(
            error = %err,
            "mouse: failed to spawn dedicated Raw Input thread; falling back to window pump"
        );
        return false;
    }
    match rx.recv() {
        Ok(Ok(sink_hwnd)) => {
            ACTIVE.store(true, Ordering::Release);
            tracing::info!(
                hwnd = format_args!("{sink_hwnd:#x}"),
                "mouse: dedicated real-time Raw Input thread active (HWND_MESSAGE + RIDEV_INPUTSINK, LARP_MOUSE_RAW_THREAD=1)"
            );
            true
        }
        Ok(Err(reason)) => {
            tracing::warn!(
                reason,
                "mouse: dedicated Raw Input thread init failed; falling back to window pump"
            );
            false
        }
        Err(_) => {
            tracing::warn!(
                "mouse: dedicated Raw Input thread exited during startup; falling back to window pump"
            );
            false
        }
    }
}

#[cfg(all(windows, not(test)))]
fn sink_thread_main(ready: std::sync::mpsc::SyncSender<Result<usize, String>>) {
    use windows_sys::Win32::Foundation::HWND;
    use windows_sys::Win32::System::LibraryLoader::GetModuleHandleW;
    use windows_sys::Win32::System::Threading::{
        GetCurrentThread, SetThreadPriority, THREAD_PRIORITY_ABOVE_NORMAL,
    };
    use windows_sys::Win32::UI::Input::{RAWINPUTDEVICE, RIDEV_INPUTSINK, RegisterRawInputDevices};
    use windows_sys::Win32::UI::WindowsAndMessaging::{
        CreateWindowExW, DispatchMessageW, GetMessageW, HWND_MESSAGE, MSG, RegisterClassExW,
        WNDCLASSEXW,
    };

    larp_tracy::thread_name("legend: raw-mouse");

    // Keep USB HID packet draining ahead of heavy recording/worker threads.
    // SAFETY: current thread pseudo-handle is always valid.
    unsafe {
        let _ = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    }

    // UTF-16 NUL-terminated class name: "LegendRawMouseSink\0".
    const CLASS_NAME: &[u16] = &[
        b'L' as u16, b'e' as u16, b'g' as u16, b'e' as u16, b'n' as u16, b'd' as u16,
        b'R' as u16, b'a' as u16, b'w' as u16, b'M' as u16, b'o' as u16, b'u' as u16,
        b's' as u16, b'e' as u16, b'S' as u16, b'i' as u16, b'n' as u16, b'k' as u16,
        0,
    ];

    // SAFETY: standard Win32 message-only window setup on this dedicated thread.
    let sink_hwnd: HWND = unsafe {
        let hinstance = GetModuleHandleW(std::ptr::null());
        let wc = WNDCLASSEXW {
            cbSize: size_of::<WNDCLASSEXW>() as u32,
            style: 0,
            lpfnWndProc: Some(sink_wnd_proc),
            cbClsExtra: 0,
            cbWndExtra: 0,
            hInstance: hinstance,
            hIcon: std::ptr::null_mut(),
            hCursor: std::ptr::null_mut(),
            hbrBackground: std::ptr::null_mut(),
            lpszMenuName: std::ptr::null(),
            lpszClassName: CLASS_NAME.as_ptr(),
            hIconSm: std::ptr::null_mut(),
        };
        let _ = RegisterClassExW(&wc);
        CreateWindowExW(
            0,
            CLASS_NAME.as_ptr(),
            CLASS_NAME.as_ptr(),
            0,
            0,
            0,
            0,
            0,
            HWND_MESSAGE,
            std::ptr::null_mut(),
            hinstance,
            std::ptr::null(),
        )
    };

    if sink_hwnd.is_null() {
        let err = std::io::Error::last_os_error();
        let _ = ready.send(Err(format!("CreateWindowExW(HWND_MESSAGE) failed: {err}")));
        return;
    }

    let rid = RAWINPUTDEVICE {
        usUsagePage: 0x01, // HID_USAGE_PAGE_GENERIC
        usUsage: 0x02,     // HID_USAGE_GENERIC_MOUSE
        dwFlags: RIDEV_INPUTSINK,
        hwndTarget: sink_hwnd,
    };
    // SAFETY: `rid` is initialized and `sink_hwnd` belongs to this thread.
    let registered =
        unsafe { RegisterRawInputDevices(&rid, 1, size_of::<RAWINPUTDEVICE>() as u32) != 0 };
    if !registered {
        let err = std::io::Error::last_os_error();
        unsafe {
            windows_sys::Win32::UI::WindowsAndMessaging::DestroyWindow(sink_hwnd);
        }
        let _ = ready.send(Err(format!("RegisterRawInputDevices(RIDEV_INPUTSINK) failed: {err}")));
        return;
    }

    let _ = ready.send(Ok(sink_hwnd as usize));

    let mut msg = std::mem::MaybeUninit::<MSG>::zeroed();
    // SAFETY: standard blocking Win32 message loop for `sink_hwnd`.
    unsafe {
        while GetMessageW(msg.as_mut_ptr(), std::ptr::null_mut(), 0, 0) > 0 {
            DispatchMessageW(msg.as_ptr());
        }
    }
    ACTIVE.store(false, Ordering::Release);
}

#[cfg(all(windows, not(test)))]
unsafe extern "system" fn sink_wnd_proc(
    hwnd: windows_sys::Win32::Foundation::HWND,
    message: u32,
    wparam: usize,
    lparam: isize,
) -> isize {
    use windows_sys::Win32::Foundation::HWND;
    use windows_sys::Win32::UI::WindowsAndMessaging::{
        DefWindowProcW, GA_ROOT, GetAncestor, GetForegroundWindow, WM_INPUT,
    };

    if message == WM_INPUT {
        if let Some((captured, cap_hwnd, menu_open, map_open)) = super::mouse::raw_sink_state() {
            // Fast gate before `GetRawInputData`: skip foreground query when uncaptured.
            if captured && cap_hwnd != 0 && !menu_open && !map_open {
                // SAFETY: read-only OS foreground/ancestor queries.
                let (fg, root) = unsafe {
                    let fg = GetForegroundWindow() as usize;
                    let root = if fg == cap_hwnd {
                        cap_hwnd
                    } else {
                        GetAncestor(cap_hwnd as HWND, GA_ROOT) as usize
                    };
                    (fg, root)
                };
                if should_ingest_sink_delta(captured, cap_hwnd, fg, root, menu_open, map_open)
                    && let Some((dx, dy)) = super::mouse::read_raw_mouse_delta_live(lparam)
                {
                    super::mouse::ingest_raw_mouse_delta(dx, dy);
                }
            }
        }
        // Standard Win32 contract: always forward `WM_INPUT` to `DefWindowProcW`
        // so Windows performs required cleanup on the input handle.
        return unsafe { DefWindowProcW(hwnd, message, wparam, lparam) };
    }
    unsafe { DefWindowProcW(hwnd, message, wparam, lparam) }
}

#[cfg(test)]
mod tests {
    use super::{parse_raw_thread_enabled, should_ingest_sink_delta};

    #[test]
    fn raw_thread_defaults_on_with_clean_opt_out() {
        assert!(parse_raw_thread_enabled(None));
        assert!(parse_raw_thread_enabled(Some("")));
        assert!(parse_raw_thread_enabled(Some("1")));
        assert!(parse_raw_thread_enabled(Some("on")));
        assert!(parse_raw_thread_enabled(Some("true")));
        assert!(!parse_raw_thread_enabled(Some("0")));
        assert!(!parse_raw_thread_enabled(Some("off")));
        assert!(!parse_raw_thread_enabled(Some("FALSE")));
        assert!(!parse_raw_thread_enabled(Some(" no ")));
    }

    #[test]
    fn sink_gate_blocks_background_menu_map_and_allows_foreground_capture() {
        let game = 0x1000;
        let root = 0x2000;
        let other_app = 0x9999;

        // Happy paths: foreground matches capture HWND or its root owner.
        assert!(should_ingest_sink_delta(true, game, game, game, false, false));
        assert!(should_ingest_sink_delta(true, game, root, root, false, false));

        // Blocked when uncaptured, null HWND, background app, F10 menu, or map open.
        assert!(!should_ingest_sink_delta(false, game, game, game, false, false));
        assert!(!should_ingest_sink_delta(true, 0, game, game, false, false));
        assert!(!should_ingest_sink_delta(true, game, 0, game, false, false));
        assert!(!should_ingest_sink_delta(true, game, other_app, game, false, false));
        assert!(!should_ingest_sink_delta(true, game, game, game, true, false));
        assert!(!should_ingest_sink_delta(true, game, game, game, false, true));
    }
}
